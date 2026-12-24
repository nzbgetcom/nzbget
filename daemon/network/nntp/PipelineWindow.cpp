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

namespace
{

// Jitter below this is not queuing: a fast link must not halve its depth over a few milliseconds.
constexpr std::chrono::milliseconds QUEUE_SLACK{10};

} // namespace

size_t TailPipelineDepth(size_t target, size_t queued, size_t connections) noexcept
{
	const size_t count = std::max<size_t>(1, connections);
	const size_t share = queued / count + (queued % count != 0 ? 1 : 0);
	return std::min(target, std::max<size_t>(1, share));
}

PipelineWindow::PipelineWindow(size_t minWindow, size_t maxWindow) noexcept
	: m_minWindow(std::max<size_t>(minWindow, 1)),
	  m_maxWindow(std::max(m_minWindow, maxWindow)),
	  m_window(m_minWindow),
	  m_depth(m_minWindow)
{
}

void PipelineWindow::Follow(size_t depth) noexcept
{
	m_window = m_pinned ? size_t{1} : std::clamp(depth, size_t{1}, m_maxWindow);
}

void PipelineWindow::RecordBody(std::chrono::milliseconds latency) noexcept
{
	if (!m_baseline || latency < *m_baseline)
	{
		m_baseline = latency;
	}
	const std::chrono::milliseconds base = *m_baseline;
	const std::chrono::milliseconds flatLimit = base + std::max(base / 4, QUEUE_SLACK);
	const std::chrono::milliseconds queuedLimit = std::max(base * 2, base + QUEUE_SLACK);
	if (latency > queuedLimit)
	{
		m_depth = std::max(m_minWindow, m_depth / 2);
		return;
	}
	// A clamped window says nothing about the depth the server would take: only a full window grows it.
	if (latency <= flatLimit && !m_pinned && m_window >= m_depth)
	{
		m_depth = std::min(m_depth + 1, m_maxWindow);
	}
}

void PipelineWindow::RecordLoss() noexcept
{
	m_depth = std::max(m_minWindow, m_depth / 2);
}

void PipelineWindow::SetPinned(bool pinned) noexcept { m_pinned = pinned; }

void PipelineWindow::Restart() noexcept
{
	m_depth = m_minWindow;
	m_window = m_pinned ? size_t{1} : m_minWindow;
	m_baseline.reset();
}

} // namespace network::nntp
