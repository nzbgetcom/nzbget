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
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <type_traits>
#include <vector>

#include "ArticleOutput.h"
#include "CompletionQueue.h"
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
	std::vector<std::string> groups; // the file's newsgroups, in NZB order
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
	std::vector<ServerAttempt> attempts{};
	int64_t wireBytes{0};
};

// Pendings move between the queue and a lease; a throwing move could drop an article in between.
static_assert(std::is_nothrow_move_constructible_v<Pending> && std::is_nothrow_move_assignable_v<Pending>);

/// The result of a job that is leaving, built by moving out of it: needs no memory.
inline ArticleResult TakeResult(Pending&& pending, int serverId, ArticleReport report) noexcept
{
	ArticleResult result;
	result.fileId = pending.job.fileId;
	result.messageId = std::move(pending.job.messageId);
	result.serverId = serverId;
	result.report = std::move(report);
	result.token = pending.job.token;
	result.triedServers = std::move(pending.task.failedServers);
	result.attempts = std::move(pending.attempts);
	result.wireBytes = pending.wireBytes;
	return result;
}

/// The articles waiting for a connection, in the order they are served. Guarded by the owner's mutex.
class ArticleQueue
{
public:
	using Iterator = std::deque<Pending>::iterator;

	size_t size() const noexcept { return m_items.size(); }
	bool empty() const noexcept { return m_items.empty(); }
	Iterator begin() noexcept { return m_items.begin(); }
	Iterator end() noexcept { return m_items.end(); }

	void PushBack(Pending pending) { m_items.push_back(std::move(pending)); }
	void PushFront(Pending&& pending) { m_items.push_front(std::move(pending)); }
	/// As PushBack, but the article is still in pending if there is no memory for it.
	void MoveToEnd(Pending&& pending) { m_items.push_back(std::move(pending)); }
	Iterator Erase(Iterator it) { return m_items.erase(it); }

	template <typename Matches>
	void EraseIf(Matches matches)
	{
		std::erase_if(m_items, matches);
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
