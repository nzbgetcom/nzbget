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

#include <chrono>
#include <cstddef>
#include <optional>

namespace network::nntp
{

/// Hard ceiling of a connection's adaptive pipeline depth.
inline constexpr size_t MAX_PIPELINE_DEPTH = 32;

/// Starting depth for Auto and Pipelined; Sequential stays at one, and a refusal can pin a window to one.
inline constexpr size_t DEFAULT_PIPELINE_DEPTH = 4;

/// How a server's connections pipeline BODY requests (its Mode option).
enum class PipelineMode
{
	Auto,
	Pipelined,
	Sequential
};

/// Window bounds of one connection; the window starts at min.
struct PipelineLimits
{
	size_t min;
	size_t max;
};

/// Starting depth for a server's connection count: smaller farms still start at 4, large ones at 1..2 requests.
constexpr size_t InitialPipelineDepth(size_t connections) noexcept
{
	const size_t count = connections == 0 ? size_t{1} : connections;
	const size_t share = size_t{64} / count;
	return share < 1 ? 1 : (share > DEFAULT_PIPELINE_DEPTH ? DEFAULT_PIPELINE_DEPTH : share);
}

/// Server-wide in-flight request budget for a connection count.
constexpr size_t PipelineRequestBudget(size_t connections) noexcept
{
	const size_t scaled = connections > 128 ? size_t{1024} : connections * 8;
	return scaled < 64 ? 64 : (scaled > 1024 ? 1024 : scaled);
}

/// Fair per-connection share of the server-wide request budget.
constexpr size_t PipelineConnectionCap(size_t connections) noexcept
{
	const size_t count = connections == 0 ? size_t{1} : connections;
	const size_t share = PipelineRequestBudget(count) / count;
	return share < 1 ? 1 : share;
}

/// Window bounds for a server's configured mode; a pipelining refusal may pin the window later.
constexpr PipelineLimits LimitsFor(PipelineMode mode, size_t connections = 1) noexcept
{
	switch (mode)
	{
		case PipelineMode::Auto:
		case PipelineMode::Pipelined:
			return {InitialPipelineDepth(connections), MAX_PIPELINE_DEPTH};
		case PipelineMode::Sequential:
			return {1, 1};
	}
	return {1, MAX_PIPELINE_DEPTH};
}

/// Pipeline depth of one connection. Follow runs under the component mutex or on the connection executor; no
/// synchronization. A depth of one means sequential.
class PipelineWindow final
{
public:
	PipelineWindow(size_t minWindow, size_t maxWindow) noexcept;

	size_t Window() const noexcept { return m_window; }
	/// Adaptive target this connection has learned: starts at the minimum and moves with the latency of its bodies.
	size_t Depth() const noexcept { return m_depth; }
	/// Sets the depth, clamped to [1, max]; a server pin holds it at one.
	void Follow(size_t depth) noexcept;
	/// Records the latency of one completed body: from its request to its status line, so body size does not count.
	/// The lowest latency of the session is the baseline. A latency well above it means the server queues our
	/// requests, and the depth halves. A latency at the baseline grows a full window by one. Between the two, or
	/// with a clamped window, the depth holds.
	void RecordBody(std::chrono::milliseconds latency) noexcept;
	/// The session lost requests it had in flight: the depth halves, so the next session sends fewer.
	void RecordLoss() noexcept;
	/// Holds the depth at one while the server refuses pipelining. Lifting it does not change the depth: the next
	/// Follow or Restart restores it, so a reload needs no reconnect.
	void SetPinned(bool pinned) noexcept;
	/// Starts a new session at the minimum and forgets its baseline; a server pin is kept.
	void Restart() noexcept;

private:
	size_t m_minWindow;
	size_t m_maxWindow;
	size_t m_window;
	size_t m_depth;
	std::optional<std::chrono::milliseconds> m_baseline;
	bool m_pinned{false};
};

/// Depth for a file's tail, so connections share the queued articles:
///
///     depth = min(target, max(1, ceil(queued / connections)))
size_t TailPipelineDepth(size_t target, size_t queued, size_t connections) noexcept;

} // namespace network::nntp

#endif // NETWORK_NNTP_PIPELINE_WINDOW_H
