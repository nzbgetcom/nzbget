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

#ifndef NETWORK_NNTP_ARTICLE_CLAIMER_H
#define NETWORK_NNTP_ARTICLE_CLAIMER_H

#include <cstddef>
#include <cstdint>
#include <utility>

#include "ArticleQueue.h"
#include "LeaseRegistry.h"
#include "LeaseState.h"
#include "NntpDispatcher.h"
#include "SessionStartSpacing.h"

namespace network::nntp
{

/// Searches the queue for the article a server may serve next. It never removes or reserves an article: the owner
/// applies the claim. Guarded by the owner's mutex, like the objects it refers to.
class ArticleClaimer
{
public:
	ArticleClaimer(ArticleQueue& queue, LeaseRegistry& running, NntpDispatcher& dispatcher,
				   SessionStartSpacing& sessionStarts);

	/// Dial leases that have no article yet; each one claims an article when it runs.
	size_t LeasesWithoutArticle() const;
	/// The first job some server can take, or the queue end with the dispatcher's step for the lease that failed.
	/// startsInMs is the shortest wait before a session may open, when none can open now.
	std::pair<ArticleQueue::Iterator, Acquired> Scan(int64_t now, int64_t steadyMs, int64_t& startsInMs);
	/// The first queued article this lease may serve, or the queue end. Once a lease has an article on a JoinGroup
	/// server, only files listing the selected group qualify, because one session serves one group.
	ArticleQueue::Iterator FindFor(const LeaseState& lease, const Running* running, int64_t now);
	/// FindFor starting at from, so a caller that removes a job can continue without rescanning the front.
	ArticleQueue::Iterator FindForFrom(const LeaseState& lease, const Running* running, int64_t now,
									   ArticleQueue::Iterator from);
	/// Queued articles this lease may serve, counted up to limit. Leaves the queue and tasks unchanged.
	size_t CountFor(const LeaseState& lease, const Running* running, int64_t now, size_t limit);

private:
	bool FitsGroup(const LeaseState& lease, const Running* running, const Pending& pending) const;

	ArticleQueue& m_queue;
	LeaseRegistry& m_running;
	NntpDispatcher& m_dispatcher;
	SessionStartSpacing& m_sessionStarts;
};

} // namespace network::nntp

#endif // NETWORK_NNTP_ARTICLE_CLAIMER_H
