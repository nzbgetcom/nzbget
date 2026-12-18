/*
 *  This file is part of nzbget. See <https://nzbget.com>.
 *
 *  Copyright (C) 2026 Denis <denis@nzbget.com>
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#ifndef NETWORK_NNTP_SERVER_WIRE_TIMING_H
#define NETWORK_NNTP_SERVER_WIRE_TIMING_H

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>

namespace network::nntp
{

/// Pipeline timing of one body, in seconds, from the fetcher. latency is valid when hasLatency: from the request, or
/// from the wire becoming free, to the status line. gap is valid when hasGap: the wire time since the previous body.
/// idle: the status line was not ready when it was asked for, so the pipe ran dry and the depth is too small.
struct WireSample
{
	double latency{0};
	double gap{0};
	bool hasLatency{false};
	bool hasGap{false};
	bool idle{false};
};

/// Instants of one body. prevBodyEnd is the end of the previous Ok body of the session, when there is one.
struct WireTimes
{
	std::chrono::steady_clock::time_point sentAt;
	std::chrono::steady_clock::time_point readStart; // before the status line is asked for
	std::chrono::steady_clock::time_point statusAt;
	std::chrono::steady_clock::time_point bodyEnd;
	std::optional<std::chrono::steady_clock::time_point> prevBodyEnd;
	bool sessionStart{false}; // the first status line of the session: nothing was queued ahead of it
};

/// A status line that waits longer than this was not buffered: the pipe ran dry. A buffered line is read at once.
inline constexpr std::chrono::microseconds STATUS_WAIT_IDLE{1000};

/// Classifies one body. Without a predecessor it is a latency sample only. With one, a body whose status was already
/// buffered was queued behind the previous body, so its gap is the wire time; a body that had to wait was not, so its
/// latency starts when the wire became free and it is idle.
inline WireSample MakeWireSample(const WireTimes& t)
{
	using std::chrono::duration;
	WireSample sample;
	if (!t.prevBodyEnd)
	{
		if (!t.sessionStart)
		{
			return sample; // after a non-Ok article the request may have queued behind others: no latency
		}
		sample.latency = duration<double>(t.statusAt - t.sentAt).count();
		sample.hasLatency = true;
		return sample;
	}
	sample.idle = t.statusAt - t.readStart > STATUS_WAIT_IDLE;
	if (sample.idle)
	{
		sample.latency = duration<double>(t.statusAt - std::max(t.sentAt, *t.prevBodyEnd)).count();
		sample.hasLatency = true;
	}
	else
	{
		sample.gap = duration<double>(t.bodyEnd - *t.prevBodyEnd).count();
		sample.hasGap = true;
	}
	return sample;
}

/// Wire timing of one server, per second over the last 60 s, for PipelineDepthFromWire. Latency is the shortest time
/// from a BODY request to its first status byte: the minimum drops the time a request spends queued behind earlier
/// bodies. Gap is the time between the ends of two consecutive bodies on a busy pipe: the body's time on the wire.
/// Seconds are the caller's clock, in whole seconds. A minimum or mean over an empty window is zero.
class ServerWireTiming
{
public:
	void RecordLatency(int64_t nowSec, double seconds) noexcept
	{
		if (!std::isfinite(seconds) || seconds < 0)
		{
			return;
		}
		Second& slot = SlotFor(nowSec);
		slot.minLatency = std::min(slot.minLatency, seconds);
	}

	void RecordGap(int64_t nowSec, double seconds) noexcept
	{
		if (!std::isfinite(seconds) || seconds <= 0)
		{
			return;
		}
		Second& slot = SlotFor(nowSec);
		slot.gapSum += seconds;
		slot.gaps++;
	}

	double MinLatency(int64_t nowSec) const noexcept
	{
		double least = std::numeric_limits<double>::infinity();
		for (const Second& slot : m_seconds)
		{
			if (InWindow(slot, nowSec))
			{
				least = std::min(least, slot.minLatency);
			}
		}
		return std::isinf(least) ? 0.0 : least;
	}

	double MeanGap(int64_t nowSec) const noexcept
	{
		double sum = 0;
		uint64_t count = 0;
		for (const Second& slot : m_seconds)
		{
			if (InWindow(slot, nowSec))
			{
				sum += slot.gapSum;
				count += slot.gaps;
			}
		}
		return count == 0 ? 0.0 : sum / static_cast<double>(count);
	}

private:
	static constexpr int64_t WINDOW_SEC = 60;

	struct Second
	{
		int64_t at{-1};
		double minLatency{std::numeric_limits<double>::infinity()};
		double gapSum{0};
		uint32_t gaps{0};
	};

	static bool InWindow(const Second& slot, int64_t nowSec) noexcept
	{
		return slot.at > nowSec - WINDOW_SEC && slot.at <= nowSec;
	}

	// The slot of this second, reset when it still holds an older second.
	Second& SlotFor(int64_t nowSec) noexcept
	{
		Second& slot = m_seconds[static_cast<size_t>(((nowSec % WINDOW_SEC) + WINDOW_SEC) % WINDOW_SEC)];
		if (slot.at != nowSec)
		{
			slot = Second{};
			slot.at = nowSec;
		}
		return slot;
	}

	std::array<Second, WINDOW_SEC> m_seconds{};
};

} // namespace network::nntp

#endif // NETWORK_NNTP_SERVER_WIRE_TIMING_H
