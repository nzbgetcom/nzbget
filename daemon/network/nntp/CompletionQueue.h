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

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "ArticleFetcher.h"

namespace network::nntp
{

/// Result of one article job, reported to the owner of the queue.
struct ArticleResult
{
	int64_t fileId{0};
	std::string messageId;
	int serverId{0};
	ArticleReport report;
	uint64_t token{0};
	// Set for a withdrawn job, so the owner can resubmit it with the servers it already failed on.
	std::vector<int> triedServers;
};

/// Thread-safe MPSC queue of article results. Push may be called from any executor;
/// the owner drains it and is woken up by the wakeup callback after each push.
class CompletionQueue
{
public:
	using Wakeup = std::function<void()>;

	explicit CompletionQueue(Wakeup wakeup = {}) : m_wakeup(std::move(wakeup)) {}

	void Push(ArticleResult result)
	{
		{
			std::lock_guard lock(m_mutex);
			m_results.push_back(std::move(result));
		}
		if (m_wakeup)
		{
			m_wakeup();
		}
	}

	std::vector<ArticleResult> Drain()
	{
		std::lock_guard lock(m_mutex);
		return std::exchange(m_results, {});
	}

private:
	std::mutex m_mutex;
	std::vector<ArticleResult> m_results;
	Wakeup m_wakeup; // set once in the constructor, read without the lock
};

} // namespace network::nntp

#endif // NETWORK_NNTP_COMPLETION_QUEUE_H
