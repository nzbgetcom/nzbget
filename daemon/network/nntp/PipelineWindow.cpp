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

// Share of a round the link may stay idle. With d requests in flight it idles 1 - d * body / round, so the smallest
// depth within this tolerance is ceil((1 - tolerance) * round / body): the bandwidth-delay product in articles.
constexpr double IDLE_TOLERANCE = 0.03;
// Weight of the newest body in the moving average of transfer times.
constexpr double BODY_TIME_WEIGHT = 0.25;
// Bodies averaged plainly before the moving average takes over: the first ones set the baseline.
constexpr size_t BODY_WARMUP_SAMPLES = 8;
// Growth factor per body during warmup, while below the target: a lone request reaches the target in few round trips.
constexpr size_t GROWTH_FACTOR = 4;

size_t TailPipelineDepth(size_t target, size_t queued, size_t connections) noexcept
{
	const size_t count = std::max<size_t>(1, connections);
	const size_t share = queued / count + (queued % count != 0 ? 1 : 0);
	return std::min(target, std::max<size_t>(1, share));
}

PipelineWindow::PipelineWindow(size_t minWindow, size_t maxWindow) noexcept
	: m_minWindow(std::max<size_t>(minWindow, 1)), m_maxWindow(std::max(m_minWindow, maxWindow)), m_limit(m_maxWindow),
	  m_window(m_minWindow), m_depth(m_minWindow)
{
}

void PipelineWindow::SetLimit(size_t limit) noexcept
{
	m_limit = std::clamp(limit, m_minWindow, m_maxWindow);
	m_window = std::min(m_window, m_limit);
	m_depth = std::min(m_depth, m_limit);
}

void PipelineWindow::Follow(size_t depth) noexcept
{
	m_window = m_pinned ? size_t{1} : std::clamp(depth, size_t{1}, m_limit);
}

size_t PipelineWindow::Target() const noexcept
{
	if (m_bodyMs == 0)
	{
		return m_minWindow;
	}
	const double wanted = std::ceil((1.0 - IDLE_TOLERANCE) * m_roundMs / m_bodyMs);
	return std::clamp(static_cast<size_t>(std::min(wanted, static_cast<double>(m_limit))), m_minWindow, m_limit);
}

void PipelineWindow::RecordBody(std::chrono::milliseconds round, std::chrono::milliseconds body,
								std::chrono::milliseconds ahead) noexcept
{
	const double bodyMs = std::max(1.0, static_cast<double>(body.count()));
	const bool warming = m_bodySamples < BODY_WARMUP_SAMPLES;
	if (warming)
	{
		m_bodyMs = (m_bodyMs * static_cast<double>(m_bodySamples) + bodyMs) / static_cast<double>(m_bodySamples + 1);
		++m_bodySamples;
	}
	else
	{
		m_bodyMs = m_bodyMs + BODY_TIME_WEIGHT * (bodyMs - m_bodyMs);
	}
	// The round includes the measured body-busy time queued ahead of this body; without it, it is the bare round trip.
	m_roundMs = std::max(m_bodyMs, static_cast<double>(round.count()) - static_cast<double>(ahead.count()));
	// A clamp below the depth holds it: the samples are still valid, but the depth that produced them is not ours.
	if (m_pinned || m_window < m_depth)
	{
		return;
	}
	const size_t target = Target();
	// Up toward the target: by a factor during warmup, when the baseline is unproven, then by one per body. Down
	// snaps to the target: queueing past it only delays articles.
	if (target > m_depth)
	{
		m_depth = std::min(target, warming ? m_depth * GROWTH_FACTOR : m_depth + 1);
	}
	else
	{
		m_depth = target;
	}
}

void PipelineWindow::SetPinned(bool pinned) noexcept { m_pinned = pinned; }

void PipelineWindow::Restart() noexcept
{
	// A new session starts at the safety floor, not at the configured minimum: the first body must not overshoot a
	// short pipe, and no connection starts below the floor.
	m_depth = std::min(m_minWindow, MIN_PIPELINE_DEPTH);
	m_window = m_pinned ? size_t{1} : m_minWindow;
	InvalidatePath();
}

void PipelineWindow::InvalidatePath() noexcept
{
	m_roundMs = 0;
	m_bodyMs = 0;
	m_bodySamples = 0;
}

} // namespace network::nntp
