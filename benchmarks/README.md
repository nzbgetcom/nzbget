# Benchmarks

NNTP client benchmark for the async migration. The client (`nntp_bench`) downloads a
generated corpus from a local `nzbget --nserv` and reports throughput, CPU, latency and
allocations. The server is the stock `nzbget --nserv`, so every stage of the migration is
measured against the same server.

Not built by default. Enable with `-DENABLE_BENCHMARKS=ON`.

## Run

    python3 benchmarks/run.py                         # full matrix, ~6 min at the defaults
    python3 benchmarks/run.py --articles 50 --rtts 0  # quick check
    python3 benchmarks/compare.py OLD.json NEW.json   # Markdown table, exit 1 on regression

`run.py` builds `nntp_bench` and `nzbget` in `build/bench` (Release), generates the corpus
under `.docs/benchmarks/work`, starts `nzbget --nserv -m -i 1` on a free port, and runs one
untimed warm-up followed by the matrix (RTT x pipeline depth x repeats). Results go to
`.docs/benchmarks/results/<machine>/<commit>[-dirty]-<timestamp>.json`.

## Scenarios

- Depth: number of BODY requests sent in one write (`--depths`, default 1,8,16).
- RTT: round-trip time added by `ProxyHub` (`--rtts`, default 0,25,50,100 ms). The hub delays each
  direction by RTT/2 per chunk, so pipelined requests overlap. RTT 0 connects directly to the
  server, unless `--proxy always` puts the hub in front anyway. One hub per measured run, so
  its counters (`runs[].proxy`) cover exactly that run.
- Channel: `--channel-mbps X` caps the server-to-client bytes on the wire at X MB/s, shared by all
  connections (and servers in e2e). Valid in `--mode client` and `--mode e2e`; the e2e stall
  (`--stall-seconds`) keeps the older `DelayProxy` and needs one server and no channel.
- Servers (e2e only): `--servers 1|2` gives the daemon one or two servers, each behind its own hub listener.

## Metrics

Per run, from `nntp_bench` (one JSON line on stdout):

- `throughput_mb_s`: decoded bytes / wall time, 1 MB = 10^6 bytes.
- `cpu_s_per_gb`: process CPU time (`getrusage`) / decoded GB.
- `p50_ms`, `p95_ms`, `p99_ms`: time from a batch send to the end of each article in it.
  Nearest-rank over all articles of the run.
- `allocs_first_batch`, `allocs_steady`: `operator new` calls on the client thread, during
  the first batch (warm-up) and during all later batches. Allocation counts exclude asio
  coroutine frames, which come from asio's thread-local recycling cache.
- `max_rss_kb`: peak RSS of the client process.
- `server_cpu_s_per_gb`, `server_rss_mb`: CPU and RSS of `nzbget --nserv` (macOS only, via
  `proc_pid_rusage`; Apple silicon ticks are converted with `mach_timebase_info`).
- `driver_cpu_s_per_gb`: CPU of the `run.py` process. It includes the Python proxy, so it is
  not a property of nzbget; do not compare it across RTTs as a client cost.
- `proxy` (any run through the hub): `cpu_share` (proxy thread CPU / its wall time),
  `loop_lag_p99_ms`, `inflight_avg/max`, latency `p50/p99`, `accepts_s`, `closes_s`,
  `bytes_to_client_per_s`, `not_222`, `unframed_answers`, `errors`. Validity used for calibration:
  `cpu_share <= 0.7` and `loop_lag_p99_ms <= 10`.
- e2e: `daemon_rss_peak_mb` is the maximum of samples taken once a second and at the end, not the
  lifetime maximum; `log_timeout_lines` counts log lines containing "timeout" (approximate); the
  daemon log of each download is kept in `.docs/benchmarks/work/e2e-logs/`. A failed download is
  recorded as `failed` with its reason; the exit code is 1 when any download failed.
- `articles_failed`: articles whose decoder `Finish()` did not return `Finished`
  (including CRC mismatch). Any failure makes the run fail.

`run.py` also checks that the decoded byte count equals `articles * 65536`.

## Caveats

- Compare results from the same machine only. Keep the power source and CPU governor the
  same; `compare.py` warns when the recorded machine differs.
- `cpu_s_per_gb` covers the client process only. Server CPU is recorded separately; if the
  server saturates a core, throughput measures the server. Check `server_cpu_s_per_gb` at RTT 0
  and depth 16 before trusting the client numbers.
- Since the hub replaced `DelayProxy` for client runs at RTT > 0 without a channel, the throughput
  at RTT 25, depth 16 is about 10 % lower: 353 MB/s with `DelayProxy` against 319 MB/s with the hub
  (two repeats each, 2000 articles of 716800 bytes; repeats spread under 0.1 %). The hub's per-chunk
  protocol parsing costs the driver about 0.6 s/GB. Results before this change are not directly
  comparable at RTT > 0; RTT 0 is unchanged.
- Client CPU per GB rises with RTT even without the proxy: `nzbget --nserv -w 25` (no proxy,
  depth 1) gives about 3.6-4.5 s/GB against 0.54 s/GB at RTT 0 for the same data. The cause is
  inside the client and is not yet located.
- RTT is a Python proxy on loopback, not a real network. It is accurate only while
  `depth * 64 KiB / RTT` stays well below what the proxy can forward.
- With fewer than about 200 articles, `cpu_s_per_gb` is noisy, because fixed costs
  dominate the small payload.
- Corpus file name is `Some.Long.Release.Name.2026.1080p.WEB-DL.bin`. Names longer than
  15 characters are heap allocated by the yEnc decoder, so the allocation counts are
  realistic only with a long name.
- Not a CI gate: shared runners are too noisy for the 10 % threshold.
