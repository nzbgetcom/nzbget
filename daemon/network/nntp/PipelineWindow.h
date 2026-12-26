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

#ifndef NETWORK_NNTP_PIPELINE_WINDOW_H
#define NETWORK_NNTP_PIPELINE_WINDOW_H

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>

namespace network::nntp
{

/// Hard ceiling of a connection's adaptive pipeline depth. Above the largest plausible per-connection
/// BDP with headroom, and it bounds the damage of a bad measurement or a bad cap source.
inline constexpr size_t MAX_PIPELINE_DEPTH = 16;

/// Starting depth for Auto and Pipelined; Sequential stays at one, and a refusal can pin a window to one.
inline constexpr size_t DEFAULT_PIPELINE_DEPTH = 4;

/// Hard safety floor of an Auto/Pipelined connection's adaptive depth.
inline constexpr size_t MIN_PIPELINE_DEPTH = 2;

/// How a server's connections pipeline BODY requests (its Mode option).
enum class PipelineMode
{
	Auto,
	Pipelined,
	Sequential
};

// Target = ceil((1 - idle) * round_us / body_us), idle = 3%, in exact integer math.
inline constexpr uint32_t IDLE_SCALE_NUM = 970;
inline constexpr uint32_t IDLE_SCALE_DEN = 1000;

// Weight of the newest body in the moving average of transfer times: 1/4, so one spike moves the target 25%.
inline constexpr uint64_t BODY_TIME_DIV = 4;

inline constexpr size_t BODY_WARMUP_SAMPLES = 8;

// Warmup growth factor per body, while below the target.
inline constexpr size_t GROWTH_FACTOR = 4;

/// A pipeline depth (what Follow moves). Not interchangeable with a cap.
struct PipelineDepth
{
	size_t value;
};

/// A budget share (a ceiling). Not interchangeable with a depth.
struct PipelineCap
{
	size_t value;
};

/// Window bounds of one connection; the window starts at min. At least one, and min <= max.
struct WindowBounds
{
	size_t min;
	size_t max;
	constexpr WindowBounds(size_t lo, size_t hi) noexcept
		: min(std::max<size_t>(std::min(lo, hi), 1)), max(std::max(std::max(lo, hi), min))
	{
	}
};

/// Pipeline limits for a connection slot (min and max depth).
using PipelineLimits = WindowBounds;

/// Starting depth for a server's connection count: smaller farms still start at 4, large ones
/// share the budget down to the Auto/Pipelined safety floor.
constexpr size_t InitialPipelineDepth(size_t connections) noexcept
{
	const size_t share = size_t{64} / (connections == 0 ? size_t{1} : connections);
	const size_t bounded = share > DEFAULT_PIPELINE_DEPTH ? DEFAULT_PIPELINE_DEPTH : share;
	return bounded < MIN_PIPELINE_DEPTH ? MIN_PIPELINE_DEPTH : bounded;
}

/// Connections usable for a server's tail: its configured count, or its leases and warm idle
/// sessions when those are more (a lowered setting while old sessions still run). At least one,
/// so a division is defined.
constexpr size_t PipelineConnections(size_t configured, size_t active, size_t idle) noexcept
{
	const size_t open = active + idle;
	const size_t usable = configured > open ? configured : open;
	return usable > 0 ? usable : size_t{1};
}

/// Server-wide in-flight request budget for a connection count.
constexpr size_t PipelineRequestBudget(size_t connections) noexcept
{
	const size_t scaled = connections > 128 ? size_t{1024} : connections * 8;
	return scaled < 64 ? 64 : (scaled > 1024 ? 1024 : scaled);
}

/// Fair per-connection share of the server-wide request budget (a PipelineCap).
constexpr PipelineCap PipelineConnectionCap(size_t connections) noexcept
{
	const size_t count = connections == 0 ? size_t{1} : connections;
	const size_t share = PipelineRequestBudget(count) / count;
	return PipelineCap{share < 1 ? 1 : share};
}

/// Window bounds for a server's configured mode and connection count. Auto and Pipelined start
/// at the shared connection-aware depth and learn from measurements; Sequential stays at one.
/// A refusal may pin the window later.
constexpr WindowBounds LimitsFor(PipelineMode mode, size_t connections = 1) noexcept
{
	return mode == PipelineMode::Sequential ? WindowBounds{1, 1}
										   : WindowBounds{InitialPipelineDepth(connections), MAX_PIPELINE_DEPTH};
}

/// Pipeline depth of one connection. Follow runs under the component mutex or on the connection
/// executor; no synchronization. A depth of one means sequential.
/// A new-socket path (Restart) and a reuse path (InvalidatePath) are distinct: reuse keeps the
/// learned depth and only clears the measurements.
class PipelineWindow final
{
public:
	explicit constexpr PipelineWindow(WindowBounds bounds) noexcept
		: m_minWindow(bounds.min), m_maxWindow(bounds.max), m_limit(bounds.max),
		  m_window(bounds.min), m_depth(bounds.min)
	{
	}

	size_t Window() const noexcept { return m_window; }

	/// The depth this connection has learned. Cold start at the window's floor; warmup grows it
	/// toward Target() by a factor of four, later bodies by one; a drop snaps it to Target().
	size_t Depth() const noexcept { return m_depth; }

	/// The depth that keeps the link busy, within the limit; the minimum until a body has completed.
	size_t Target() const noexcept;

	/// Bare round trip (request to complete body, without the transfers queued ahead of it), in µs.
	uint64_t RoundUs() const noexcept { return m_roundUs; }

	/// Moving average of one article's transfer time, in µs.
	uint64_t BodyUs() const noexcept { return m_bodyUs; }

	/// Caps the depth and the window at the connection's share of the server budget; a lower cap
	/// lowers the depth now. Never clamps the depth to the window (that erased learned depth).
	void SetLimit(PipelineCap cap) noexcept;

	/// Sets the window, clamped to [1, cap]; a server pin holds it at one.
	void Follow(PipelineDepth depth) noexcept;

	/// Records one completed body: its round trip from request, its transfer time, and the
	/// measured body-busy time queued ahead of it when it was sent. That time is part of its
	/// round, so it is taken out of the round trip. Integer µs throughout; no double in the hot path.
	void RecordBody(std::chrono::milliseconds round, std::chrono::milliseconds body,
					std::chrono::milliseconds ahead = std::chrono::milliseconds{0}) noexcept;

	/// Holds the depth at one while the server refuses pipelining. Lifting it does not change the
	/// depth: the next Follow or Restart restores it, so a reload needs no reconnect.
	void SetPinned(bool pinned) noexcept;

	/// Starts a NEW session at this window's floor. New socket only; idle reuse calls
	/// InvalidatePath() instead — never this, or the learned depth is thrown away on warm reuse.
	void Restart() noexcept;

	/// Forgets the measured round and transfer times (and the cached target) after an idle reuse,
	/// since the path may have changed. The depth is kept; the next body relearns both.
	void InvalidatePath() noexcept;

private:
	size_t ComputeTarget() const noexcept;

	size_t   m_minWindow;
	size_t   m_maxWindow;
	size_t   m_limit;
	size_t   m_window;
	size_t   m_depth;
	size_t   m_bodySamples{0};
	size_t   m_cachedTarget{0};
	size_t   m_cachedAtWindow{0};
	uint64_t m_roundUs{0};
	uint64_t m_bodyUs{0};
	uint64_t m_lastTargetRound{0};
	uint64_t m_lastTargetBody{0};
	bool	 m_pinned{false};
};

/// Depth for a file's tail, so connections share the queued articles:
///
///     depth = min(target, max(1, ceil(queued / connections)))
size_t TailPipelineDepth(size_t target, size_t queued, size_t connections) noexcept;

} // namespace network::nntp

#endif // NETWORK_NNTP_PIPELINE_WINDOW_H
