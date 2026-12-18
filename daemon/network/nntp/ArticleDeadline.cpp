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

#include "ArticleDeadline.h"

namespace network::nntp
{

using Clock = std::chrono::steady_clock;

ArticleDeadline::ArticleDeadline(PublishCap publish) : m_publish(std::move(publish)) {}

ArticleDeadline::~ArticleDeadline() { Stop(); }

void ArticleDeadline::Start(Clock::duration budget)
{
	m_bounded = budget > Clock::duration::zero();
	m_running = false;
	m_remaining = budget;
	if (m_bounded)
	{
		Resume();
	}
	else
	{
		Publish(std::nullopt);
	}
}

void ArticleDeadline::Pause()
{
	if (!m_running)
	{
		return;
	}
	m_remaining = Left();
	m_running = false;
	Publish(std::nullopt);
}

void ArticleDeadline::Resume()
{
	if (m_running || !m_bounded)
	{
		return;
	}
	m_running = true;
	m_runningSince = Clock::now();
	// A budget already used up publishes a past cap, which the next read reports at once.
	Publish(m_runningSince + m_remaining);
}

void ArticleDeadline::Stop() noexcept
{
	if (m_running)
	{
		m_remaining = Left();
		m_running = false;
	}
	try
	{
		Publish(std::nullopt);
	}
	catch (...)
	{
		// A cap that stays set can only end later reads early, so a failed withdrawal fails closed.
	}
}

bool ArticleDeadline::Expired() const noexcept { return m_bounded && Left() <= Clock::duration::zero(); }

Clock::duration ArticleDeadline::Left() const noexcept
{
	return m_running ? m_remaining - (Clock::now() - m_runningSince) : m_remaining;
}

void ArticleDeadline::Publish(std::optional<Clock::time_point> cap)
{
	if (m_publish)
	{
		m_publish(cap);
	}
}

} // namespace network::nntp
