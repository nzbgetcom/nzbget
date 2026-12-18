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

#ifndef NETWORK_NNTP_ARTICLE_QUEUE_H
#define NETWORK_NNTP_ARTICLE_QUEUE_H

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <ranges>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <vector>

#include "ArticleOutput.h"
#include "NntpDispatcher.h"
#include "WrittenRanges.h"

namespace network::nntp
{

/// One article to download. fileTime, desiredServerId, force and extraPriority are the
/// retention and admission inputs of NntpDispatcher::Begin(); directRenameProbe is the admission input Submit copies
/// into the task.
struct ArticleJob
{
	int64_t fileId{0};
	std::string messageId;
	std::string group;
	int64_t fileTime{0};	// NZB file time in seconds since the epoch
	int desiredServerId{0}; // 0 = none
	bool force{false};
	bool extraPriority{false};
	// The first article a paused file gets from Direct Rename: admitted while its file is held, since its hash
	// unpauses the pars.
	bool directRenameProbe{false};
	// Servers this article already failed on, sorted; a resubmitted job does not return to them.
	std::vector<int> triedServers;
	// Foreign-article gate inputs (NZB values); zero or empty = not checked.
	int64_t encodedBytes{0};
	int64_t maxFileSize{0}; // NZB bound on the header file size, see ArticleExpectation
	// Ranges already written for this file, shared with the owner, which adds to them as articles complete.
	std::shared_ptr<WrittenRanges> written;
	uint64_t token{0};					   // opaque owner id, echoed in ArticleResult
	std::shared_ptr<ArticleOutput> output; // receives the accepted article's bytes on the disk component's lanes
	// Disk lane of the article, shared by its attempts: the first attempt binds it, a retry reuses it so its ops queue
	// behind the dropped attempt's. Initialise to UNBOUND_LANE; a null binding leaves retries unordered.
	std::shared_ptr<std::atomic<size_t>> diskLane;
};

/// A job waiting for a connection, with its retry state.
struct Pending
{
	ArticleJob job;
	ArticleTask task;
	uint64_t submitSeq{0}; // submit position; a cancel of the file covers the positions up to its own
};

// Pendings move between the queue and a lease; a throwing move could drop an article in between.
static_assert(std::is_nothrow_move_constructible_v<Pending> && std::is_nothrow_move_assignable_v<Pending>);

/// The articles waiting for a connection, in the order they are served. Guarded by the owner's mutex.
class ArticleQueue
{
public:
	using Iterator = std::deque<Pending>::iterator;

	size_t size() const noexcept { return m_items.size(); }
	bool empty() const noexcept { return m_items.empty(); }
	/// Queued articles this server may still serve, counted up to limit: those that have not failed on it.
	size_t QueuedFor(int serverId, size_t limit) const noexcept
	{
		size_t count = 0;
		for (auto it = m_items.begin(); it != m_items.end() && count < limit; ++it)
		{
			if (std::ranges::find(it->task.failedServers, serverId) == it->task.failedServers.end())
			{
				++count;
			}
		}
		return count;
	}
	Iterator begin() noexcept { return m_items.begin(); }
	Iterator end() noexcept { return m_items.end(); }

	void PushBack(Pending pending) { m_items.push_back(std::move(pending)); }
	void PushFront(Pending&& pending) { m_items.push_front(std::move(pending)); }
	Iterator Erase(Iterator it) { return m_items.erase(it); }

	template <typename Matches>
	void EraseIf(Matches matches)
	{
		std::erase_if(m_items, matches);
	}

	/// Removes and returns the first queued job that matches.
	template <typename Matches>
	std::optional<Pending> TakeFirst(Matches matches)
	{
		for (auto it = m_items.begin(); it != m_items.end(); ++it)
		{
			if (matches(*it))
			{
				std::optional<Pending> taken = std::move(*it);
				m_items.erase(it);
				return taken;
			}
		}
		return std::nullopt;
	}

	/// Removes every queued job and returns them in queue order.
	std::deque<Pending> TakeAll()
	{
		std::deque<Pending> all;
		all.swap(m_items);
		return all;
	}

private:
	std::deque<Pending> m_items;
};

} // namespace network::nntp

#endif // NETWORK_NNTP_ARTICLE_QUEUE_H
