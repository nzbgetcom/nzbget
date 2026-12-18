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

#include "nzbget.h"

#include "PipelineWindow.h"

#include <algorithm>
#include <cmath>

namespace network::nntp
{

namespace
{
constexpr double LOAD_FACTOR = 1.25;
// The exact product of an integer demand can round just above it; the tolerance keeps it from taking one more slot.
constexpr double CEIL_TOLERANCE = 1e-9;
// Depth of a connection before the server's load has been measured.
constexpr size_t UNMEASURED_DEPTH = 2;
} // namespace

size_t PipelineDepthFromWire(double latency, double wireGap) noexcept
{
	const bool measured = std::isfinite(latency) && std::isfinite(wireGap) && latency >= 0 && wireGap > 0;
	if (!measured)
	{
		return UNMEASURED_DEPTH;
	}
	// clamped before the conversion, so a huge ratio cannot overflow it
	const double demand = std::ceil((latency / wireGap + 1.0) * LOAD_FACTOR - CEIL_TOLERANCE);
	return static_cast<size_t>(std::clamp(demand, 1.0, static_cast<double>(MAX_PIPELINE_DEPTH)));
}

size_t TailPipelineDepth(size_t target, size_t queued, size_t connections) noexcept
{
	return std::min(target, std::max<size_t>(1, queued / std::max<size_t>(1, connections)));
}

PipelineWindow::PipelineWindow(size_t minWindow, size_t maxWindow) noexcept
	: m_minWindow(std::max<size_t>(minWindow, 1)), m_maxWindow(std::max(m_minWindow, maxWindow)), m_window(m_minWindow)
{
}

void PipelineWindow::Follow(size_t depth) noexcept
{
	m_window = m_pinned ? size_t{1} : std::clamp(depth, m_minWindow, m_maxWindow);
}

void PipelineWindow::SetPinned(bool pinned) noexcept { m_pinned = pinned; }

void PipelineWindow::DisablePipelining() noexcept
{
	m_minWindow = 1;
	m_maxWindow = 1;
	m_window = 1;
}

void PipelineWindow::Restart() noexcept { m_window = m_pinned ? size_t{1} : m_minWindow; }

} // namespace network::nntp
