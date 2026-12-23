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

#ifndef NETWORK_NNTP_COMPLETION_QUEUE_H
#define NETWORK_NNTP_COMPLETION_QUEUE_H

#include <algorithm>
#include <cstdint>
#include <functional>
#include <mutex>
#include <new>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "ArticleFetcher.h"

namespace network::nntp
{

/// Result of one article job, reported to the owner of the queue.
/// One server's answer to an article; a session that failed before answering is not listed.
struct ServerAttempt
{
	int serverId{0};
	bool success{false};
};

struct ArticleResult
{
	int64_t fileId{0};
	std::string messageId;
	int serverId{0};
	ArticleReport report;
	uint64_t token{0};
	// Set for a withdrawn job, so the owner can resubmit it with the servers it already failed on.
	std::vector<int> triedServers;
	// Every attempt of this submission, in order.
	std::vector<ServerAttempt> attempts{};
	int64_t wireBytes{0}; // bytes received for the article over all its attempts
};

// A reserved Push relies on this: moving a result must not allocate.
static_assert(std::is_nothrow_move_constructible_v<ArticleResult>);

/// Thread-safe MPSC queue of article results. Push may be called from any executor;
/// the owner drains it and is woken up by the wakeup callback after each push.
class CompletionQueue
{
public:
	using Wakeup = std::function<void()>;

	explicit CompletionQueue(Wakeup wakeup = {}) : m_wakeup(std::move(wakeup)) {}

	/// Makes room for one more result, so that publishing it later needs no memory: a result the owner never gets
	/// leaves its article running for good. Throws bad_alloc.
	void Reserve()
	{
		std::lock_guard lock(m_mutex);
		const size_t needed = m_results.size() + m_expected + 1;
		if (needed > m_results.capacity())
		{
			m_results.reserve(std::max(needed, m_results.capacity() * 2));
		}
		++m_expected;
	}

	void Push(ArticleResult result)
	{
		{
			std::lock_guard lock(m_mutex);
			m_results.push_back(std::move(result));
			if (m_expected > 0)
			{
				--m_expected;
			}
		}
		if (m_wakeup)
		{
			m_wakeup();
		}
	}

	std::vector<ArticleResult> Drain()
	{
		std::lock_guard lock(m_mutex);
		std::vector<ArticleResult> next;
		try
		{
			next.reserve(m_expected);
		}
		catch (const std::bad_alloc&)
		{
			// The results are still handed out; only the room for the expected ones is lost.
		}
		return std::exchange(m_results, std::move(next));
	}

private:
	std::mutex m_mutex;
	std::vector<ArticleResult> m_results;
	size_t m_expected{0}; // reserved results that were not pushed yet
	Wakeup m_wakeup; // set once in the constructor, read without the lock
};

} // namespace network::nntp

#endif // NETWORK_NNTP_COMPLETION_QUEUE_H
