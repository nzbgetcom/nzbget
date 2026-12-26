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

namespace network::nntp
{

size_t PipelineWindow::ComputeTarget() const noexcept
{
	if (m_bodyUs == 0)
	{
		return m_minWindow;
	}
	const uint64_t num = IDLE_SCALE_NUM * m_roundUs;
	const uint64_t den = IDLE_SCALE_DEN * m_bodyUs;
	const uint64_t wanted = (num + den - 1) / den;
	return std::clamp(static_cast<size_t>(std::min(wanted, static_cast<uint64_t>(m_limit))), m_minWindow, m_limit);
}

size_t PipelineWindow::Target() const noexcept
{
	return ComputeTarget();
}

void PipelineWindow::SetLimit(PipelineCap cap) noexcept
{
	m_limit = std::clamp(cap.value, m_minWindow, m_maxWindow);
	m_window = std::min(m_window, m_limit);
	m_depth  = std::min(m_depth, m_limit); // clamp depth to the CAP only — never to m_window
}

void PipelineWindow::Follow(PipelineDepth depth) noexcept
{
	m_window = m_pinned ? size_t{1} : std::clamp(depth.value, size_t{1}, m_limit);
}

void PipelineWindow::RecordBody(std::chrono::milliseconds round, std::chrono::milliseconds body,
								std::chrono::milliseconds ahead) noexcept
{
	const uint64_t bodyUs = std::max<uint64_t>(1000, static_cast<uint64_t>(body.count()) * 1000);
	const bool warming = m_bodySamples < BODY_WARMUP_SAMPLES;
	if (warming)
	{
		m_bodyUs = (m_bodyUs * static_cast<uint64_t>(m_bodySamples) + bodyUs) / static_cast<uint64_t>(m_bodySamples + 1);
		++m_bodySamples;
	}
	else
	{
		// Signed delta: a body faster than the average must move the average down, not wrap it.
		const int64_t delta = static_cast<int64_t>(bodyUs) - static_cast<int64_t>(m_bodyUs);
		m_bodyUs = static_cast<uint64_t>(static_cast<int64_t>(m_bodyUs) + delta / static_cast<int64_t>(BODY_TIME_DIV));
	}
	// The round includes the body-busy time queued ahead of this body; take it out.
	const uint64_t roundUs = static_cast<uint64_t>(round.count()) * 1000;
	const uint64_t aheadUs = static_cast<uint64_t>(ahead.count()) * 1000;
	m_roundUs = std::max(m_bodyUs, roundUs > aheadUs ? roundUs - aheadUs : uint64_t{0});

	// A clamp below the depth holds it: the samples are valid, but the depth that produced them is not ours.
	if (m_pinned || m_window < m_depth)
	{
		if (m_window != m_cachedAtWindow)
		{
			m_cachedTarget = 0;
		}
		return;
	}

	const bool targetChanged = warming || (m_roundUs != m_lastTargetRound) || (m_bodyUs != m_lastTargetBody);
	if (targetChanged || m_cachedTarget == 0)
	{
		m_cachedTarget = ComputeTarget();
		m_lastTargetRound = m_roundUs;
		m_lastTargetBody = m_bodyUs;
		m_cachedAtWindow = m_window;
	}
	const size_t target = m_cachedTarget;

	// No growth until a real body has landed: body 1's Target() is the sentinel floor, not evidence.
	if (target > m_depth && m_bodySamples > 0)
	{
		m_depth = std::min(target, warming ? m_depth * GROWTH_FACTOR : m_depth + 1);
	}
	else if (target < m_depth)
	{
		m_depth = target;
	}
}

void PipelineWindow::SetPinned(bool pinned) noexcept { m_pinned = pinned; }

void PipelineWindow::Restart() noexcept
{
	m_depth = std::min(m_minWindow, MIN_PIPELINE_DEPTH);
	m_window = m_pinned ? size_t{1} : m_minWindow;
	InvalidatePath();
}

void PipelineWindow::InvalidatePath() noexcept
{
	// m_depth is kept on purpose: idle reuse relearns the numbers, not the depth.
	m_roundUs = 0;
	m_bodyUs = 0;
	m_bodySamples = 0;
	m_cachedTarget = 0;
	m_cachedAtWindow = 0;
	m_lastTargetRound = 0;
	m_lastTargetBody = 0;
}

size_t TailPipelineDepth(size_t target, size_t queued, size_t connections) noexcept
{
	const size_t count  = std::max<size_t>(1, connections);
	const size_t share  = queued / count + (queued % count != 0 ? 1 : 0);
	return std::min(target, std::max<size_t>(1, share));
}

} // namespace network::nntp
