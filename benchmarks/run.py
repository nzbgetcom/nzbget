#!/usr/bin/env python3
"""Runs nntp_bench over a matrix of pipeline depths and round-trip times.

Generates a corpus with `nzbget --nserv`, serves it from a local `nzbget --nserv -m`,
delays traffic with an in-process proxy when RTT > 0, and writes one JSON result file.
Standard library only.
"""

import argparse
import asyncio
import base64
import collections
import ctypes
import datetime
import functools
import hashlib
import json
import math
import os
import platform
import re
import resource
import shutil
import socket
import statistics
import subprocess
import sys
import threading
import time
from contextlib import contextmanager
from pathlib import Path
from xmlrpc.client import ServerProxy

ROOT = Path(__file__).resolve().parent.parent
SEGMENT_BYTES = 65536
# Names longer than 15 characters need heap storage in the yEnc decoder, as in real releases.
PAYLOAD_NAME = "Some.Long.Release.Name.2026.1080p.WEB-DL.bin"
RELEASE_NAME = "Some.Long.Release.Name.2026.1080p.WEB-DL"
SEGMENT_RE = re.compile(r"<segment[^>]*>([^<]+)</segment>")
FILE_RE = re.compile(r"<file\b.*?</file>", re.S)
NZB_HEADER = '<?xml version="1.0" encoding="UTF-8"?>\n<nzb xmlns="http://www.newzbin.com/DTD/2003/nzb">\n'


class RusageInfoV0(ctypes.Structure):
    _fields_ = [
        ("uuid", ctypes.c_uint8 * 16), ("user_time", ctypes.c_uint64), ("system_time", ctypes.c_uint64),
        ("pkg_idle_wkups", ctypes.c_uint64), ("interrupt_wkups", ctypes.c_uint64), ("pageins", ctypes.c_uint64),
        ("wired_size", ctypes.c_uint64), ("resident_size", ctypes.c_uint64), ("phys_footprint", ctypes.c_uint64),
        ("proc_start_abstime", ctypes.c_uint64), ("proc_exit_abstime", ctypes.c_uint64),
    ]


class MachTimebase(ctypes.Structure):
    _fields_ = [("numer", ctypes.c_uint32), ("denom", ctypes.c_uint32)]


_LIBC = ctypes.CDLL(None) if sys.platform == "darwin" else None


def log(message):
    print(message, file=sys.stderr, flush=True)


def git_info(source_root=ROOT):
    def git(*args):
        return subprocess.run(["git", *args], cwd=source_root, capture_output=True, text=True, check=True).stdout.strip()

    return git("rev-parse", "--short", "HEAD"), bool(git("status", "--porcelain"))


def cmake_cache(build_dir):
    values = {}
    for line in (build_dir / "CMakeCache.txt").read_text(errors="replace").splitlines():
        if ":" in line and "=" in line and not line.startswith(("#", "//")):
            key, _, rest = line.partition(":")
            values[key] = rest.partition("=")[2]
    return values


def compiler_version(build_dir):
    compiler = cmake_cache(build_dir).get("CMAKE_CXX_COMPILER", "")
    if not compiler:
        return "unknown"
    output = subprocess.run([compiler, "--version"], capture_output=True, text=True).stdout
    return output.splitlines()[0] if output else compiler


def cpu_model():
    try:
        if platform.system() == "Darwin":
            return subprocess.run(["sysctl", "-n", "machdep.cpu.brand_string"], capture_output=True, text=True).stdout.strip()
        for line in Path("/proc/cpuinfo").read_text().splitlines():
            if line.startswith("model name"):
                return line.partition(":")[2].strip()
    except OSError:
        pass
    return "unknown"


def machine_info():
    return {
        "system": platform.system(),
        "release": platform.release(),
        "machine": platform.machine(),
        "cpu_model": cpu_model(),
        "cpu_count": os.cpu_count(),
        "node": socket.gethostname(),
    }


def process_usage(pid):
    """CPU seconds and resident MB of another process; None off macOS."""
    if _LIBC is None:
        return None
    info = RusageInfoV0()
    if _LIBC.proc_pid_rusage(pid, 0, ctypes.byref(info)) != 0:
        raise RuntimeError(f"proc_pid_rusage failed for pid {pid}")
    timebase = MachTimebase()
    _LIBC.mach_timebase_info(ctypes.byref(timebase))
    # proc_pid_rusage reports mach absolute time ticks, which are not nanoseconds on Apple silicon.
    cpu = (info.user_time + info.system_time) * timebase.numer / timebase.denom / 1e9
    return cpu, info.resident_size / 2**20


def driver_cpu():
    usage = resource.getrusage(resource.RUSAGE_SELF)
    return usage.ru_utime + usage.ru_stime


def free_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def wait_for_port(port, timeout=10.0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            socket.create_connection(("127.0.0.1", port), timeout=0.2).close()
            return
        except OSError:
            time.sleep(0.05)
    raise RuntimeError(f"nserv did not open port {port}")


def build(build_dir):
    subprocess.run(["cmake", "-S", str(ROOT), "-B", str(build_dir), "-DENABLE_BENCHMARKS=ON", "-DCMAKE_BUILD_TYPE=Release"], check=True)
    subprocess.run(["cmake", "--build", str(build_dir), "--target", "nntp_bench", "nzbget", "--parallel", str(os.cpu_count())], check=True)


def payload_names(files):
    if files == 1:
        return [PAYLOAD_NAME]
    return [f"{i:03}.{PAYLOAD_NAME}" for i in range(1, files + 1)]


def corpus_nzb(data, files):
    """The NZB the daemon downloads: one file keeps the name nserv gives it; several files share one release NZB."""
    return data / (f"{PAYLOAD_NAME}.nzb" if files == 1 else f"{RELEASE_NAME}.nzb")


def combine_nzbs(data, names, target):
    """One NZB with the <file> entries of the per-file NZBs that nserv generated, in payload order."""
    entries = []
    for name in names:
        entries.extend(FILE_RE.findall((data / f"{name}.nzb").read_text()))
    target.write_text(NZB_HEADER + "".join(entries) + "</nzb>\n")


def prepare_corpus(nzbget, work, articles, files=1):
    if articles % files:
        raise ValueError(f"{articles} articles do not split evenly into {files} files")
    data = work / "data"
    data.mkdir(parents=True, exist_ok=True)
    names = payload_names(files)
    size = articles // files * SEGMENT_BYTES
    if any(not (data / name).exists() or (data / name).stat().st_size != size for name in names):
        for stale in data.glob("*"):
            stale.unlink()
        for name in names:
            (data / name).write_bytes(os.urandom(size))
    nzb = corpus_nzb(data, files)
    if not nzb.exists():
        subprocess.run([str(nzbget), "--nserv", "-d", str(data), "-v", "0", "-z", str(SEGMENT_BYTES), "-q"], check=True, timeout=600)
        if files > 1:
            combine_nzbs(data, names, nzb)
    ids = ["<" + match + ">" for match in SEGMENT_RE.findall(nzb.read_text())]
    if len(ids) != articles:
        raise RuntimeError(f"expected {articles} segments in {nzb}, found {len(ids)}")
    ids_path = work / "ids.txt"
    ids_path.write_text("\n".join(ids) + "\n")
    return data, ids_path


@contextmanager
def nserv(nzbget, data, port, log_path):
    with open(log_path, "w") as logfile:
        proc = subprocess.Popen([str(nzbget), "--nserv", "-d", str(data), "-m", "-i", "1", "-p", str(port), "-v", "0"], stdout=logfile, stderr=subprocess.STDOUT)
        try:
            wait_for_port(port)
            yield proc
        finally:
            proc.terminate()
            try:
                proc.wait(10)
            except subprocess.TimeoutExpired:
                proc.kill()


class DelayProxy:
    """Adds one-way delay to both directions. Each chunk is released at its due time, so pipelined requests overlap."""

    def __init__(self, target_port, one_way_seconds, stall_seconds=0.0, stall_at=0):
        self.target_port = target_port
        self.delay = one_way_seconds
        # After the stall_at-th BODY request from the client, everything the server sends is held for stall_seconds:
        # the answer to that request is the one that waits, so the stall lands in the status line, as a silent server.
        self.stall_seconds = stall_seconds
        self.stall_at = stall_at
        self.requests = 0
        self.triggered = False
        self.port = free_port()
        self.loop = None
        self.server = None
        self.ready = threading.Event()
        self.thread = threading.Thread(target=self._run, daemon=True)

    def start(self):
        self.thread.start()
        if not self.ready.wait(10):
            raise RuntimeError("delay proxy did not start")

    def stop(self):
        self.loop.call_soon_threadsafe(self.loop.stop)
        self.thread.join(10)

    def _run(self):
        self.loop = asyncio.new_event_loop()
        asyncio.set_event_loop(self.loop)
        self.server = self.loop.run_until_complete(asyncio.start_server(self._handle, "127.0.0.1", self.port))
        self.ready.set()
        self.loop.run_forever()
        self.server.close()
        self.loop.run_until_complete(self.server.wait_closed())
        self.loop.close()

    async def _handle(self, client_reader, client_writer):
        try:
            server_reader, server_writer = await asyncio.open_connection("127.0.0.1", self.target_port)
        except OSError:
            client_writer.close()
            return
        pair = {"hold_until": 0.0}  # the silence applies to the connection that carried the request, only
        await asyncio.gather(self._relay(client_reader, server_writer, False, pair),
                             self._relay(server_reader, client_writer, True, pair), return_exceptions=True)

    def _count_requests(self, data, pair):
        """Starts the silence at the stall_at-th BODY request (single-threaded: no lock needed)."""
        if not self.stall_seconds or self.stall_at <= 0 or self.triggered:
            return
        before = self.requests
        self.requests += data.count(b"BODY ")
        if before < self.stall_at <= self.requests:
            self.triggered = True
            pair["hold_until"] = time.monotonic() + self.stall_seconds

    async def _relay(self, reader, writer, from_server, pair):
        queue = asyncio.Queue()

        async def read_chunks():
            try:
                while data := await reader.read(65536):
                    due = time.monotonic() + self.delay
                    if from_server:
                        due = max(due, pair["hold_until"])
                    else:
                        self._count_requests(data, pair)
                    await queue.put((due, data))
            finally:
                await queue.put(None)

        async def write_chunks():
            while (item := await queue.get()) is not None:
                due, data = item
                wait = due - time.monotonic()
                if wait > 0:
                    await asyncio.sleep(wait)
                writer.write(data)
                await writer.drain()
            writer.close()

        await asyncio.gather(read_chunks(), write_chunks(), return_exceptions=True)


class TokenBucket:
    """Paces bytes to a rate. asyncio.Lock queues the waiters first come, first served. size must not exceed burst."""

    def __init__(self, rate_bytes_per_s, burst_bytes):
        self.rate = rate_bytes_per_s
        self.burst = burst_bytes
        self.tokens = burst_bytes
        self.updated = time.monotonic()
        self.lock = asyncio.Lock()

    async def acquire(self, size):
        if size > self.burst:
            raise ValueError(f"{size} bytes exceed the burst of {self.burst}")
        async with self.lock:
            while True:
                now = time.monotonic()
                self.tokens = min(self.burst, self.tokens + (now - self.updated) * self.rate)
                self.updated = now
                if self.tokens >= size:
                    self.tokens -= size
                    return
                await asyncio.sleep((size - self.tokens) / self.rate)


class CommandFramer:
    """Splits the client's bytes into command lines; a line may arrive in several chunks."""

    def __init__(self):
        self.tail = b""

    def feed(self, data):
        *lines, self.tail = (self.tail + data).split(b"\r\n")
        return lines


class ResponseFramer:
    """Splits the server's bytes into status codes. A 222 body ends with CRLF '.' CRLF, which may straddle chunks, so
    an unfinished body keeps only the last four bytes and never accumulates.
    shortcut: multi-line answers other than 222 (ARTICLE 220, LIST) are not framed; the bench sends only BODY,
    upgrade when another command is measured."""

    END = b"\r\n.\r\n"

    def __init__(self):
        self.pending = bytearray()
        self.in_body = False

    def feed(self, data):
        self.pending += data
        codes = []
        while True:
            if self.in_body:
                end = self.pending.find(self.END)
                if end < 0:
                    del self.pending[:-(len(self.END) - 1)]
                    return codes
                del self.pending[:end + len(self.END)]
                self.in_body = False
                codes.append(b"222")
            else:
                end = self.pending.find(b"\r\n")
                if end < 0:
                    return codes
                code = bytes(self.pending[:3])
                if code == b"222":
                    del self.pending[:end]  # the CRLF stays: the terminator's CRLF is the one in front of the '.'
                    self.in_body = True
                else:
                    del self.pending[:end + 2]
                    codes.append(code)


def percentile(values, fraction):
    if not values:
        return None
    ordered = sorted(values)
    return ordered[min(len(ordered), math.ceil(fraction * len(ordered))) - 1]


class ProxyMetrics:
    """Counters of one ProxyHub. Written by the hub's loop thread only and read after stop(), so no locks."""

    def __init__(self):
        self.started = time.monotonic()
        self.finished = None
        self.cpu_s = 0.0
        self.accepts = []
        self.closes = []
        self.inflight = 0
        self.inflight_max = 0
        self.inflight_area = 0.0  # time integral of the in-flight count, in request-seconds
        self.inflight_since = self.started
        self.bodies_requested = 0
        self.latencies_ms = []
        self.refused = 0
        self.idle_total_s = 0.0
        self.idle_max_s = 0.0
        self.bytes_per_second = collections.Counter()
        self.queue_max = 0
        self.loop_lag_ms = []
        self.unframed_answers = 0
        self.errors = []

    def _integrate(self, now):
        self.inflight_area += self.inflight * (now - self.inflight_since)
        self.inflight_since = now

    def _change_inflight(self, delta, now):
        self._integrate(now)
        self.inflight += delta
        self.inflight_max = max(self.inflight_max, self.inflight)

    def accepted(self, now):
        self.accepts.append(now - self.started)

    def closed(self, now):
        self.closes.append(now - self.started)

    def request(self, is_body, now):
        if is_body:
            self._change_inflight(1, now)
            self.bodies_requested += 1

    def answered(self, is_body, ok, latency_s, now):
        if not is_body:
            return
        self._change_inflight(-1, now)
        if ok:
            self.latencies_ms.append(latency_s * 1000)
        else:
            self.refused += 1

    def idle(self, seconds):
        """Client-side gap from a BODY answer to the next BODY, so it includes the client's own reaction time."""
        self.idle_total_s += seconds
        self.idle_max_s = max(self.idle_max_s, seconds)

    def unframed_answer(self):
        self.unframed_answers += 1

    def error(self, error):
        if len(self.errors) < 10:  # a failing observer fails on every chunk; the first messages say what broke
            self.errors.append(repr(error))

    def bytes_to_client(self, size, now):
        self.bytes_per_second[int(now - self.started)] += size

    def queued(self, chunks):
        self.queue_max = max(self.queue_max, chunks)

    def loop_lag(self, lag_ms):
        self.loop_lag_ms.append(lag_ms)

    def finish(self, now, cpu_s):
        self._integrate(now)
        self.finished = now
        self.cpu_s = cpu_s

    def summary(self):
        duration = self.finished - self.started
        seconds = max(self.bytes_per_second, default=-1) + 1
        return {
            "duration_s": duration,
            "cpu_share": self.cpu_s / duration,
            "loop_lag_p99_ms": percentile(self.loop_lag_ms, 0.99),
            "accepts_s": self.accepts,
            "closes_s": self.closes,
            "bodies_requested": self.bodies_requested,
            "bodies_completed": len(self.latencies_ms),
            "not_222": self.refused,
            "latency_ms": {"p50": percentile(self.latencies_ms, 0.5), "p99": percentile(self.latencies_ms, 0.99)},
            "inflight_avg": self.inflight_area / duration,
            "inflight_max": self.inflight_max,
            "idle_s": {"total": self.idle_total_s, "max": self.idle_max_s},
            "bytes_to_client_per_s": [self.bytes_per_second[s] for s in range(seconds)],
            "queue_chunks_max": self.queue_max,
            "unframed_answers": self.unframed_answers,
            "errors": self.errors,
        }


class ConnectionWire:
    """One client connection as the proxy sees it: the client's commands paired with the server's answers in request
    order, so the pairs stay aligned. The greeting is the first answer and has no command. Only BODY is timed and
    counted in flight; other commands (AUTHINFO, GROUP) are paired but not measured.
    Idle starts only after a BODY answer that empties the queue, so a non-BODY command still pending at that moment
    (a BODY answered before the AUTHINFO that follows it) leaves that idle period uncounted: an undercount, never an
    overcount."""

    MULTI_LINE_CODES = frozenset({b"100", b"101", b"215", b"220", b"221", b"224", b"225", b"230", b"231", b"282"})

    def __init__(self, metrics):
        self.metrics = metrics
        self.commands = CommandFramer()
        self.answers = ResponseFramer()
        self.unanswered = collections.deque()  # (is_body, time the command was read)
        self.greeted = False
        self.idle_since = None

    def command_read(self, data, now):
        for line in self.commands.feed(data):
            is_body = line.split(b" ", 1)[0].upper() == b"BODY"
            if is_body and self.idle_since is not None:
                self.metrics.idle(now - self.idle_since)
                self.idle_since = None
            self.unanswered.append((is_body, now))
            self.metrics.request(is_body, now)

    def answer_written(self, data, now):
        self.metrics.bytes_to_client(len(data), now)
        for code in self.answers.feed(data):
            if not self.greeted:
                self.greeted = True
            elif self.unanswered:
                is_body, requested = self.unanswered.popleft()
                self.metrics.answered(is_body, code == b"222", now - requested, now)
                if is_body and not self.unanswered:
                    self.idle_since = now
            if code in self.MULTI_LINE_CODES:
                self.metrics.unframed_answer()  # its lines are read as status lines from here on: the stats are unreliable


class ProxyHub:
    """Every listener shares one loop and one thread. The server-to-client bytes of all connections share one
    TokenBucket, which is the channel. A relay reads its next chunk only after the bucket has released the tokens for
    the current one, so the backpressure reaches the server's TCP window instead of an unbounded proxy queue.
    shortcut: stall injection stays in DelayProxy, upgrade it here when the stall experiment runs on the hub."""

    CHUNK = 65536
    LAG_TICK_S = 0.01

    def __init__(self, channel_bytes_per_s=0.0):
        self.channel = channel_bytes_per_s
        self.listeners = []  # (target_port, listen_port, one_way_seconds)
        self.loop = None
        self.bucket = None
        self.metrics = ProxyMetrics()
        self.ready = threading.Event()
        self.thread = threading.Thread(target=self._run, daemon=True)

    def add_listener(self, target_port, one_way_seconds):
        port = free_port()
        self.listeners.append((target_port, port, one_way_seconds))
        return port

    def start(self):
        self.thread.start()
        if not self.ready.wait(10):
            raise RuntimeError("proxy hub did not start")

    def stop(self):
        self.loop.call_soon_threadsafe(self.loop.stop)
        self.thread.join(10)
        if self.thread.is_alive():
            raise RuntimeError("proxy hub did not stop within 10 s")

    def stats(self):
        """Read after a successful stop(): before that, the window has no end and the summary cannot be built."""
        return self.metrics.summary()

    def _run(self):
        self.metrics = ProxyMetrics()  # the window opens with the loop, not with the constructor
        cpu_start = time.thread_time()
        self.loop = asyncio.new_event_loop()
        asyncio.set_event_loop(self.loop)
        # Four chunks of burst: with one, a sleep that overshoots loses its tokens to the cap and the channel runs 8-14%
        # slow (measured against the 25 and 5 MB/s limits).
        self.bucket = TokenBucket(self.channel, 4 * self.CHUNK) if self.channel > 0 else None
        servers = [self.loop.run_until_complete(asyncio.start_server(
            functools.partial(self._handle, target, one_way), "127.0.0.1", port))
            for target, port, one_way in self.listeners]
        self.loop.create_task(self._sample_loop_lag())
        self.ready.set()
        self.loop.run_forever()
        for server in servers:
            server.close()
        # Relays of connections still open at stop() would keep wait_closed() waiting, so they are cancelled first.
        pending = asyncio.all_tasks(self.loop)
        for task in pending:
            task.cancel()
        if pending:
            self.loop.run_until_complete(asyncio.gather(*pending, return_exceptions=True))
        for server in servers:
            self.loop.run_until_complete(server.wait_closed())
        self.metrics.finish(time.monotonic(), time.thread_time() - cpu_start)  # after the closes, which are counted
        self.loop.close()

    async def _sample_loop_lag(self):
        """How late the loop wakes up: a blocked loop shows here, next to the proxy's CPU share."""
        while True:
            due = time.monotonic() + self.LAG_TICK_S
            await asyncio.sleep(self.LAG_TICK_S)
            self.metrics.loop_lag((time.monotonic() - due) * 1000)

    async def _handle(self, target_port, one_way, client_reader, client_writer):
        self.metrics.accepted(time.monotonic())
        try:
            server_reader, server_writer = await asyncio.open_connection("127.0.0.1", target_port)
            wire = ConnectionWire(self.metrics)
            await asyncio.gather(self._relay(client_reader, server_writer, one_way, None, on_read=wire.command_read),
                                 self._relay(server_reader, client_writer, one_way, self.bucket,
                                             on_write=wire.answer_written),
                                 return_exceptions=True)
        except OSError:
            client_writer.close()
        finally:
            self.metrics.closed(time.monotonic())

    def _observe(self, observer, data, now):
        if observer is None:
            return
        try:
            observer(data, now)
        except Exception as error:  # an observer bug must not cut the relayed stream; stats() reports it
            self.metrics.error(error)

    def _queue_chunks(self, one_way, bucket):
        """Chunks in flight that a limited channel needs (rate times RTT, plus a few); unlimited when there is no channel."""
        if bucket is None:
            return 0
        return 4 + math.ceil(2 * one_way * self.channel / self.CHUNK)

    async def _relay(self, reader, writer, one_way, bucket, on_read=None, on_write=None):
        """on_read sees each chunk as it arrives, on_write as it goes to the peer; both are optional observers."""
        queue = asyncio.Queue(maxsize=self._queue_chunks(one_way, bucket))

        async def read_chunks():
            try:
                while data := await reader.read(self.CHUNK):
                    self._observe(on_read, data, time.monotonic())
                    if bucket:
                        await bucket.acquire(len(data))
                    await queue.put((time.monotonic() + one_way, data))
                    if bucket:  # the queue of the limited direction is the one backpressure acts on
                        self.metrics.queued(queue.qsize())
            except Exception:  # a failed read ends the stream like EOF; the writer must still see the end marker
                pass
            await queue.put(None)

        async def write_chunks():
            try:
                while (item := await queue.get()) is not None:
                    due, data = item
                    wait = due - time.monotonic()
                    if wait > 0:
                        await asyncio.sleep(wait)
                    writer.write(data)
                    self._observe(on_write, data, time.monotonic())
                    await writer.drain()
            finally:
                writer.close()

        reading = asyncio.ensure_future(read_chunks())
        try:
            await write_chunks()
        except OSError:
            pass  # the peer went away; the reader is stopped below so it cannot wait on a full queue
        finally:
            reading.cancel()
            await asyncio.gather(reading, return_exceptions=True)


def measured_run(bench, ids_path, port, depth, server_pid):
    server_before = process_usage(server_pid)
    driver_before = driver_cpu()
    result = run_bench(bench, ids_path, port, depth)
    driver = driver_cpu() - driver_before
    server_after = process_usage(server_pid)
    gigabytes = result["bytes"] / 1e9
    result["driver_cpu_s"] = driver
    result["driver_cpu_s_per_gb"] = driver / gigabytes
    if server_after is not None:
        server_cpu = server_after[0] - server_before[0]
        result["server_cpu_s"] = server_cpu
        result["server_cpu_s_per_gb"] = server_cpu / gigabytes
        result["server_rss_mb"] = server_after[1]
    return result


def run_bench(bench, ids_path, port, depth):
    proc = subprocess.run([str(bench), "--ids", str(ids_path), "--port", str(port), "--depth", str(depth)], capture_output=True, text=True, timeout=3600)
    lines = proc.stdout.strip().splitlines()
    if not lines:
        raise RuntimeError(f"nntp_bench printed nothing (exit {proc.returncode}): {proc.stderr.strip()}")
    result = json.loads(lines[-1])
    if proc.returncode != 0 or result["error"] or result["articles_failed"]:
        raise RuntimeError(f"nntp_bench failed at depth {depth}: {result}")
    return result


def median_if_present(group, key):
    values = [r[key] for r in group if key in r]
    return statistics.median(values) if values else None


def max_if_present(group, key):
    values = [r[key] for r in group if key in r]
    return max(values) if values else None


def summarize(runs):
    groups = {}
    for run in runs:
        groups.setdefault((run["depth"], run["rtt_ms"]), []).append(run)
    summary = []
    for (depth, rtt_ms), group in sorted(groups.items()):
        throughput = [r["throughput_mb_s"] for r in group]
        summary.append({
            "depth": depth,
            "rtt_ms": rtt_ms,
            "repeats": len(group),
            "throughput_mb_s": {"min": min(throughput), "median": statistics.median(throughput), "max": max(throughput)},
            "cpu_s_per_gb_median": statistics.median(r["cpu_s_per_gb"] for r in group),
            "p50_ms_median": statistics.median(r["p50_ms"] for r in group),
            "p95_ms_median": statistics.median(r["p95_ms"] for r in group),
            "p99_ms_median": statistics.median(r["p99_ms"] for r in group),
            "allocs_steady_max": max(r["allocs_steady"] for r in group),
            "driver_cpu_s_per_gb_median": statistics.median(r["driver_cpu_s_per_gb"] for r in group),
            "server_cpu_s_per_gb_median": median_if_present(group, "server_cpu_s_per_gb"),
            "server_rss_mb_max": max_if_present(group, "server_rss_mb"),
        })
    return summary


E2E_TIMEOUT_S = 900


DEFAULT_DAEMON_OPTIONS = "ArticleCache=0 DirectWrite=yes"
DAEMON_OPTIONS = DEFAULT_DAEMON_OPTIONS
# e2e only: one server status line held for STALL_SECONDS (see DelayProxy); 0 disables it.
STALL_SECONDS = 0.0
STALL_AT = 0


def write_daemon_config(path, maindir, rpc_port, server_ports, connections):
    server_lines = [line for number, port in enumerate(server_ports, 1) for line in (
        f"Server{number}.host=127.0.0.1", f"Server{number}.port={port}",
        f"Server{number}.connections={connections}", f"Server{number}.level=0")]
    lines = [
        f"MainDir={maindir}", "DestDir=${MainDir}/complete", "InterDir=${MainDir}/intermediate",
        "TempDir=${MainDir}/temp", "QueueDir=${MainDir}/queue", "NzbDir=${MainDir}/nzb",
        f"LogFile={maindir}/nzbget.log", "WriteLog=append", "DetailTarget=log", "InfoTarget=log",
        "WarningTarget=log", "ErrorTarget=log", "DebugTarget=none", "CrashTrace=no", "CrashDump=no",
        "FlushQueue=yes", *DAEMON_OPTIONS.split(), "Unpack=no", "ParCheck=no", "NzbDirInterval=0",
        f"ConfigTemplate={ROOT / 'nzbget.conf'}", f"WebDir={ROOT / 'webui'}",
        "ControlIP=127.0.0.1", f"ControlPort={rpc_port}", "ControlUsername=", "ControlPassword=",
        *server_lines,
    ]
    path.write_text("\n".join(lines) + "\n")


@contextmanager
def nzbget_daemon(nzbget, config, rpc_port, log_path):
    with open(log_path, "w") as logfile:
        proc = subprocess.Popen([str(nzbget), "-c", str(config), "-s", "-o", "outputmode=log"], stdout=logfile, stderr=subprocess.STDOUT)
        try:
            wait_for_port(rpc_port)
            yield proc
        finally:
            proc.terminate()
            try:
                proc.wait(30)
            except subprocess.TimeoutExpired:
                proc.kill()


def wait_for_history(rpc, nzb_name, timeout, daemon):
    """Returns the history entry and the peak resident MB (None off macOS). The peak is the maximum of the samples
    taken here, one a second and at the end; it is not the process's lifetime maximum."""
    deadline = time.monotonic() + timeout
    peak_mb = None
    next_sample = 0.0
    while time.monotonic() < deadline:
        if daemon.poll() is not None:
            raise RuntimeError(f"daemon exited with code {daemon.returncode} before {nzb_name} finished")
        if time.monotonic() >= next_sample:
            usage = process_usage(daemon.pid)
            if usage is not None:
                peak_mb = max(peak_mb or 0.0, usage[1])
            next_sample = time.monotonic() + 1.0
        for entry in rpc.history():
            if entry["NZBFilename"] == nzb_name:
                return entry, peak_mb
        time.sleep(0.05)
    raise RuntimeError(f"{nzb_name} did not finish within {timeout}s")


TIMEOUT_LINE_RE = re.compile(r"timed out|timeout", re.IGNORECASE)


def archive_daemon_log(work, name):
    """Keeps the daemon's log of one download and counts its timeout lines (an approximation by text); None if no log."""
    source = work / "e2e-main" / "nzbget.log"
    if not source.exists():
        return None
    (work / "e2e-logs").mkdir(parents=True, exist_ok=True)
    shutil.copyfile(source, work / "e2e-logs" / f"{name}.log")
    return sum(1 for line in source.read_text(errors="replace").splitlines() if TIMEOUT_LINE_RE.search(line))


def sha256_of(path):
    digest = hashlib.sha256()
    with open(path, "rb") as stream:
        for chunk in iter(lambda: stream.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def daemon_download(nzbget, work, nzb_path, server_ports, connections, articles, expected_shas=None):
    """One full download by a fresh daemon. Wall time runs from append to the history entry.
    With expected_shas, the output files must hash to exactly these digests, or the run fails."""
    maindir = work / "e2e-main"
    shutil.rmtree(maindir, ignore_errors=True)
    maindir.mkdir(parents=True)
    config = work / "e2e.conf"
    rpc_port = free_port()
    write_daemon_config(config, maindir, rpc_port, server_ports, connections)
    rpc = ServerProxy(f"http://127.0.0.1:{rpc_port}/xmlrpc")
    size = articles * SEGMENT_BYTES
    with nzbget_daemon(nzbget, config, rpc_port, work / "e2e-daemon.log") as daemon:
        before = process_usage(daemon.pid)
        started = time.monotonic()
        rpc.append(nzb_path.name, base64.standard_b64encode(nzb_path.read_bytes()).decode(), "bench", 0, False, False, "", 0, "FORCE", [])
        entry, rss_peak_mb = wait_for_history(rpc, nzb_path.name, E2E_TIMEOUT_S, daemon)
        wall = time.monotonic() - started
        after = process_usage(daemon.pid)
    if not entry["Status"].startswith("SUCCESS"):
        raise RuntimeError(f"download finished with status {entry['Status']}")
    result = {"bytes": size, "wall_s": wall, "throughput_mb_s": size / wall / 1e6, "status": entry["Status"]}
    if before is not None:
        cpu = after[0] - before[0]
        result.update(daemon_cpu_s=cpu, daemon_cpu_s_per_gb=cpu / (size / 1e9),
                      daemon_rss_peak_mb=max(rss_peak_mb or 0.0, after[1]))
    if expected_shas is not None:
        outputs = [path for path in (maindir / "complete").rglob("*") if path.is_file()]
        if len(outputs) != len(expected_shas):
            raise RuntimeError(f"expected {len(expected_shas)} output files, found {len(outputs)}")
        digests = sorted(sha256_of(path) for path in outputs)
        if digests != sorted(expected_shas):
            raise RuntimeError(f"output sha256 values {digests} differ from corpus {expected_shas}")
        result["sha256"] = digests
    return result


@contextmanager
def shaped_path(server_port, rtt_ms, servers, channel_mbps, proxy_always):
    """Yields the ports the client dials, one per server, and the ProxyHub measuring them (None when not shaped).
    The stall experiment keeps its DelayProxy: it holds one status line, which the hub does not do."""
    if rtt_ms == 0 and channel_mbps == 0 and not proxy_always:
        yield [server_port] * servers, None
    elif STALL_SECONDS > 0:
        proxy = DelayProxy(server_port, rtt_ms / 2000, STALL_SECONDS, STALL_AT)
        proxy.start()
        try:
            yield [proxy.port], None
        finally:
            proxy.stop()
    else:
        hub = ProxyHub(channel_mbps * 1e6)
        ports = [hub.add_listener(server_port, rtt_ms / 2000) for _ in range(servers)]
        hub.start()
        try:
            yield ports, hub
        finally:
            hub.stop()


def run_e2e(nzbget, data, nzb_path, work, articles, rtts, connections, repeats, servers, channel_mbps, proxy_always,
            expected_shas=None):
    port = free_port()
    runs = []
    with nserv(nzbget, data, port, work / "nserv.log"):
        for rtt in rtts:
            for conn in connections:
                for repeat in range(1, repeats + 1):
                    name = f"rtt{rtt}-conn{conn}-servers{servers}-repeat{repeat}"
                    log(f"e2e {name}")
                    # The path is per download, so the hub's counters cover exactly this run.
                    with shaped_path(port, rtt, servers, channel_mbps, proxy_always) as (server_ports, hub):
                        try:
                            result = daemon_download(nzbget, work, nzb_path, server_ports, conn, articles, expected_shas)
                        except Exception as error:  # a failed download is recorded and the matrix goes on
                            reason = f"{type(error).__name__}: {error}"
                            log(f"FAILED {name}: {reason}")
                            result = {"failed": reason}
                    result["log_timeout_lines"] = archive_daemon_log(work, name)
                    if hub is not None:
                        result["proxy"] = hub.stats()
                    runs.append({"rtt_ms": rtt, "connections": conn, "servers": servers, "repeat": repeat, **result})
    return runs


def summarize_e2e(runs):
    groups = {}
    for run in runs:
        groups.setdefault((run["servers"], run["connections"], run["rtt_ms"]), []).append(run)
    summary = []
    for (servers, connections, rtt_ms), group in sorted(groups.items()):
        throughput = [r["throughput_mb_s"] for r in group if "failed" not in r]
        summary.append({
            "servers": servers,
            "connections": connections,
            "rtt_ms": rtt_ms,
            "repeats": len(group),
            "failed": sum("failed" in r for r in group),
            "throughput_mb_s": ({"min": min(throughput), "median": statistics.median(throughput), "max": max(throughput)}
                                if throughput else None),
            "wall_s_median": median_if_present(group, "wall_s"),
            "daemon_cpu_s_per_gb_median": median_if_present(group, "daemon_cpu_s_per_gb"),
            "daemon_rss_peak_mb_max": max_if_present(group, "daemon_rss_peak_mb"),
        })
    return summary


def print_e2e(summary):
    print(f"{'servers':>7} {'conn':>5} {'rtt ms':>6} {'failed':>6} {'MB/s median':>12} {'wall s':>8} {'daemon s/GB':>11} {'daemon RSS':>10}")
    for row in summary:
        throughput = "n/a" if row["throughput_mb_s"] is None else f"{row['throughput_mb_s']['median']:.1f}"
        wall = "n/a" if row["wall_s_median"] is None else f"{row['wall_s_median']:.2f}"
        cpu = "n/a" if row["daemon_cpu_s_per_gb_median"] is None else f"{row['daemon_cpu_s_per_gb_median']:.3f}"
        rss = "n/a" if row["daemon_rss_peak_mb_max"] is None else f"{row['daemon_rss_peak_mb_max']:.1f}"
        print(f"{row['servers']:>7} {row['connections']:>5} {row['rtt_ms']:>6} {row['failed']:>6} "
              f"{throughput:>12} {wall:>8} {cpu:>11} {rss:>10}")


def write_output(build_dir, results_dir, mode, params, runs, summary):
    commit, dirty = git_info(Path(cmake_cache(build_dir).get("CMAKE_HOME_DIRECTORY", ROOT)))
    stamp = datetime.datetime.now().strftime("%Y%m%dT%H%M%S")
    output = {
        "commit": commit,
        "dirty": dirty,
        "timestamp": stamp,
        "compiler": compiler_version(build_dir),
        "build_type": cmake_cache(build_dir).get("CMAKE_BUILD_TYPE", "unknown"),
        "machine": machine_info(),
        "mode": mode,
        "params": params,
        "runs": runs,
        "summary": summary,
    }
    machine_dir = results_dir / re.sub(r"[^A-Za-z0-9_.-]", "-", socket.gethostname())
    machine_dir.mkdir(parents=True, exist_ok=True)
    out_path = machine_dir / f"{mode}-{commit}{'-dirty' if dirty else ''}-{stamp}.json"
    out_path.write_text(json.dumps(output, indent=2) + "\n")
    print(f"results: {out_path}")


def main():
    global DAEMON_OPTIONS, SEGMENT_BYTES
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--articles", type=int, default=500)
    parser.add_argument("--files", type=int, default=1,
                        help="payload files in the NZB; the articles are split evenly between them")
    parser.add_argument("--depths", default="1,8,16")
    parser.add_argument("--rtts", default="0,25,50,100", help="round-trip times in ms")
    parser.add_argument("--repeats", type=int, default=3)
    parser.add_argument("--build-dir", default=str(ROOT / "build" / "bench"))
    parser.add_argument("--work", default=str(ROOT / ".docs" / "benchmarks" / "work"))
    parser.add_argument("--results", default=str(ROOT / ".docs" / "benchmarks" / "results"))
    parser.add_argument("--skip-build", action="store_true")
    parser.add_argument("--mode", choices=["client", "e2e"], default="client",
                        help="client: nntp_bench against nserv; e2e: full daemon download through RPC")
    parser.add_argument("--connections", default="1,10,50", help="daemon connections to the server (e2e only)")
    parser.add_argument("--servers", type=int, choices=[1, 2], default=1,
                        help="e2e only: daemon servers, each behind its own hub listener; they share the channel")
    parser.add_argument("--daemon-options", default=DEFAULT_DAEMON_OPTIONS,
                        help="space-separated nzbget options for the e2e daemon, e.g. 'ArticleCache=256 DirectWrite=no'")
    parser.add_argument("--segment-bytes", type=int, default=SEGMENT_BYTES,
                        help="article size in bytes; 716800 (700 KiB) is close to real segments")
    parser.add_argument("--nzbget-bin", default="", help="nzbget binary to measure; default build-dir/nzbget")
    parser.add_argument("--label", default="", help="variant name stored in the result file")
    parser.add_argument("--verify", action="store_true",
                        help="e2e only: compare each output file's sha256 with the corpus; a mismatch marks the run failed")
    parser.add_argument("--stall-seconds", type=float, default=0.0,
                        help="e2e only, needs RTT > 0: hold one server status line for this many seconds")
    parser.add_argument("--stall-at", type=int, default=0,
                        help="e2e only: index of the status line to hold (1-based)")
    parser.add_argument("--channel-mbps", type=float, default=0.0,
                        help="limit in MB/s (10^6 bytes) on the server-to-client bytes on the wire, shared by all "
                             "connections (and servers); 0 = no limit")
    parser.add_argument("--proxy", choices=["auto", "always"], default="auto",
                        help="'always' runs the proxy hub even at RTT 0")
    args = parser.parse_args()
    if args.channel_mbps < 0:
        parser.error("--channel-mbps must not be negative")
    if args.mode == "client" and args.servers > 1:
        parser.error("--servers needs --mode e2e")
    global STALL_SECONDS, STALL_AT
    STALL_SECONDS = args.stall_seconds
    STALL_AT = args.stall_at
    DAEMON_OPTIONS = args.daemon_options
    SEGMENT_BYTES = args.segment_bytes

    depths = [int(x) for x in args.depths.split(",")]
    rtts = [int(x) for x in args.rtts.split(",")]
    if STALL_SECONDS > 0 and (args.mode != "e2e" or 0 in rtts or args.servers > 1 or args.channel_mbps > 0
                              or args.proxy == "always"):
        # The stall lives in the delay proxy: RTT > 0, one server, no hub.
        parser.error("--stall-seconds needs --mode e2e, RTT > 0, one server, and no --channel-mbps or --proxy always")
    connections = [int(x) for x in args.connections.split(",")]
    build_dir = Path(args.build_dir).resolve()
    work = Path(args.work).resolve()
    results_dir = Path(args.results).resolve()
    bench = build_dir / "benchmarks" / "nntp_bench"
    nzbget = Path(args.nzbget_bin).resolve() if args.nzbget_bin else build_dir / "nzbget"

    if not args.skip_build:
        log("building nntp_bench and nzbget (Release, ENABLE_BENCHMARKS=ON)")
        build(build_dir)

    data, ids_path = prepare_corpus(nzbget, work, args.articles, args.files)
    base_params = {"articles": args.articles, "files": args.files, "segment_bytes": SEGMENT_BYTES,
                   "repeats": args.repeats, "label": args.label, "nzbget": str(nzbget),
                   "channel_mbps": args.channel_mbps, "proxy": args.proxy}
    if args.mode == "e2e":
        expected_shas = [sha256_of(data / name) for name in payload_names(args.files)] if args.verify else None
        runs = run_e2e(nzbget, data, corpus_nzb(data, args.files), work, args.articles, rtts, connections,
                       args.repeats, args.servers, args.channel_mbps, args.proxy == "always", expected_shas)
        params = {**base_params, "server": "nserv -m -i 1", "daemon": f"{DAEMON_OPTIONS} Unpack=no",
                  "connections": connections, "servers": args.servers, "client_only": False, "verify": args.verify,
                  "stall": {"seconds": STALL_SECONDS, "at": STALL_AT}}
        summary = summarize_e2e(runs)
        write_output(build_dir, results_dir, "e2e", params, runs, summary)
        print_e2e(summary)
        if any("failed" in r for r in runs):
            sys.exit(1)  # the JSON is written first: the failures are in it, and the exit code says the matrix is not clean
        return
    port = free_port()

    runs = []
    with nserv(nzbget, data, port, work / "nserv.log") as server:
        log("warm-up (untimed)")
        run_bench(bench, ids_path, port, 8)
        for rtt in rtts:
            for depth in depths:
                for repeat in range(1, args.repeats + 1):
                    log(f"rtt={rtt}ms depth={depth} repeat={repeat}/{args.repeats}")
                    # Per run, as in e2e: the hub's counters cover exactly this measurement.
                    with shaped_path(port, rtt, 1, args.channel_mbps, args.proxy == "always") as (client_ports, hub):
                        result = measured_run(bench, ids_path, client_ports[0], depth, server.pid)
                    if hub is not None:
                        result["proxy"] = hub.stats()
                    if result["bytes"] != args.articles * SEGMENT_BYTES:
                        raise RuntimeError(f"byte count mismatch at depth {depth}: {result['bytes']}")
                    runs.append({"depth": depth, "rtt_ms": rtt, "repeat": repeat, **result})

    summary = summarize(runs)
    write_output(build_dir, results_dir, "client", {**base_params, "server": "nserv -m -i 1", "client_only": True}, runs, summary)

    print(f"{'depth':>5} {'rtt ms':>6} {'MB/s median':>12} {'client s/GB':>11} {'server s/GB':>11} {'driver s/GB':>11} {'server RSS':>10} {'p99 ms':>8}")
    for row in summary:
        server_cpu = row["server_cpu_s_per_gb_median"]
        server_rss = row["server_rss_mb_max"]
        print(f"{row['depth']:>5} {row['rtt_ms']:>6} {row['throughput_mb_s']['median']:>12.1f} "
              f"{row['cpu_s_per_gb_median']:>11.3f} "
              f"{'n/a' if server_cpu is None else f'{server_cpu:.3f}':>11} "
              f"{row['driver_cpu_s_per_gb_median']:>11.3f} "
              f"{'n/a' if server_rss is None else f'{server_rss:.1f}':>10} "
              f"{row['p99_ms_median']:>8.2f}")


if __name__ == "__main__":
    main()
