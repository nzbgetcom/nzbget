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

#include <cstddef>

namespace network::nntp
{

/// Largest window the adaptive depth may reach on one connection. The wire formula (PipelineDepthFromWire) needs about
/// 1.25 * L * rate / S requests; at a 625 MB/s share (10 GB/s over 16 connections), 1 MB articles and 50 ms, that is 40,
/// so 32 is the bound that covers the usual cases. Requests beyond the need gain nothing and add cancel work.
inline constexpr size_t MAX_PIPELINE_DEPTH = 32;
/// Window Auto and Pipelined start at and never fall below. Four is deep enough to hide the request round trip on
/// ordinary links, while Sequential stays at one and a refusal can still pin the window at one.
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

/// Auto and Pipelined start at DEFAULT_PIPELINE_DEPTH and follow the measured wire timing; Sequential never does. A
/// server that refuses pipelining is pinned to one request at a time at its next claim
/// (NntpComponent::FollowPipelineLocked), whatever the load says.
constexpr PipelineLimits LimitsFor(PipelineMode mode) noexcept
{
	switch (mode)
	{
		case PipelineMode::Auto:
		case PipelineMode::Pipelined:
			return {DEFAULT_PIPELINE_DEPTH, MAX_PIPELINE_DEPTH};
		case PipelineMode::Sequential:
			return {1, 1};
	}
	return {1, MAX_PIPELINE_DEPTH};
}

/// Depth of the BODY pipeline on one connection. The depth comes from the server's wire timing (Follow) and does not
/// grow by itself. One writer at a time, no synchronization: Follow runs under the component mutex while the connection
/// is idle, or on its executor while it serves a lease.
/// A window of 1 is sequential mode, so disabling pipelining pins min = max = 1.
class PipelineWindow final
{
public:
	PipelineWindow(size_t minWindow, size_t maxWindow) noexcept;

	size_t Window() const noexcept { return m_window; }

	/// Sets the depth, clamped to [min, max]; a server pin holds it at one.
	void Follow(size_t depth) noexcept;
	/// Holds the depth at one while the server refuses pipelining. Lifting it does not change the depth: the next
	/// Follow or Restart restores it, so a reload needs no reconnect.
	void SetPinned(bool pinned) noexcept;
	/// Pins this window at 1 for the life of the connection. Used by a lone 500 only: the article may be at fault.
	void DisablePipelining() noexcept;
	/// Starts a new session at the minimum; a rejection and a server pin are kept.
	void Restart() noexcept;

private:
	size_t m_minWindow;
	size_t m_maxWindow;
	size_t m_window;
	bool m_pinned{false};
};

/// Pipeline depth one connection needs to keep the wire busy:
///
///     depth = clamp(ceil((latency / wireGap + 1) * 1.25), 1, MAX_PIPELINE_DEPTH)
///
/// latency: shortest time from writing a BODY request to its first status byte (L).
/// wireGap: seconds the wire needs for one body, S / rate (T), measured between body ends of a busy pipe.
///
/// Why: with d requests in flight a body starts once its request has waited L, and each body occupies the wire for T.
/// The wire stays busy when (d - 1) * T >= L, so d >= L / T + 1 is the smallest depth that reaches the wire rate.
/// A deeper pipe gains nothing and adds cancel work. The 1.25 margin covers jitter and sits inside the ceiling, so it
/// scales the whole demand instead of adding a step. A missing or non-finite measurement gives 2.
size_t PipelineDepthFromWire(double latency, double wireGap) noexcept;

/// The depth for a file's tail: the connections share the queued articles instead of one taking them all.
///
///     depth = min(target, max(1, queued / connections))
size_t TailPipelineDepth(size_t target, size_t queued, size_t connections) noexcept;

} // namespace network::nntp

#endif // NETWORK_NNTP_PIPELINE_WINDOW_H
