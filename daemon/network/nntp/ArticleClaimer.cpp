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
	if (!m_dispatcher.HasFreeConnection() || LeasesWithoutArticle() >= m_queue.size())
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
	return FindForFrom(lease, running, now, m_queue.begin());
}

ArticleQueue::Iterator ArticleClaimer::FindForFrom(const LeaseState& lease, const Running* running, int64_t now,
												   ArticleQueue::Iterator from)
{
	return std::ranges::find_if(from,
								m_queue.end(),
								[&](Pending& pending)
								{
									return FitsGroup(lease, running, pending) &&
										m_dispatcher.Join(pending.task, lease.serverId, now);
								});
}

size_t ArticleClaimer::CountFor(const LeaseState& lease, const Running* running, int64_t now, size_t limit)
{
	size_t count = 0;
	for (auto it = m_queue.begin(); it != m_queue.end() && count < limit; ++it)
	{
		if (FitsGroup(lease, running, *it) && m_dispatcher.CanJoin(it->task, lease.serverId, now))
		{
			++count;
		}
	}
	return count;
}

bool ArticleClaimer::FitsGroup(const LeaseState& lease, const Running* running, const Pending& pending) const
{
	if (running == nullptr || running->kind != LeaseKind::Article || !lease.connect.joinGroup)
	{
		return true;
	}
	const std::vector<std::string>& groups = pending.job.groups;
	if (groups.empty())
	{
		return true;
	}
	const std::string_view group = lease.slot.connection->Group();
	return std::ranges::find(groups, group) != groups.end();
}

} // namespace network::nntp
