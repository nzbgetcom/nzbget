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

#include <algorithm>
#include <string_view>

#include "ArticleClaimer.h"

namespace network::nntp
{

ArticleClaimer::ArticleClaimer(ArticleQueue& queue, LeaseRegistry& running, NntpDispatcher& dispatcher,
							   SessionStartSpacing& sessionStarts)
	: m_queue(queue), m_running(running), m_dispatcher(dispatcher), m_sessionStarts(sessionStarts)
{
}

size_t ArticleClaimer::LeasesWithoutArticle() const
{
	const auto& entries = m_running.Entries();
	return static_cast<size_t>(std::ranges::count_if(entries,
													 [](const auto& entry)
													 {
														 const Running& running = entry.second;
														 return running.kind == LeaseKind::Dial && !running.finishing;
													 }));
}

// The first job some server can take is served; a job that must wait does not hold back the jobs behind it.
// Leases without an article are started only while there are fewer of them than queued articles: each claims one.
std::pair<ArticleQueue::Iterator, Acquired> ArticleClaimer::Scan(int64_t now, int64_t steadyMs, int64_t& startsInMs)
{
	if (LeasesWithoutArticle() >= m_queue.size())
	{
		return {m_queue.end(), Acquired{}};
	}
	const auto mayOpen = [this, steadyMs, &startsInMs](int serverId)
	{
		const int64_t wait = m_sessionStarts.WaitMs(serverId, steadyMs);
		if (wait > 0)
		{
			startsInMs = startsInMs == 0 ? wait : std::min(startsInMs, wait);
			return false;
		}
		return true;
	};
	Acquired acquired;
	auto chosen = m_queue.begin();
	for (; chosen != m_queue.end(); ++chosen)
	{
		acquired = m_dispatcher.Acquire(chosen->task, now, mayOpen);
		if (acquired.step == Step::Leased || acquired.step == Step::Failed)
		{
			break;
		}
	}
	return {chosen, acquired};
}

ArticleQueue::Iterator ArticleClaimer::FindFor(const LeaseState& lease, const Running* running, int64_t now)
{
	const bool started = running != nullptr && running->kind == LeaseKind::Article;
	const std::string_view group = lease.slot.connection->Group();
	return std::ranges::find_if(m_queue,
								[&](Pending& pending)
								{
									if (started && pending.job.group != group)
									{
										return false;
									}
									return m_dispatcher.Join(pending.task, lease.serverId, now);
								});
}

} // namespace network::nntp
