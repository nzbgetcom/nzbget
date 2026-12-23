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

#ifndef NETWORK_NNTP_ARTICLE_RESULTS_H
#define NETWORK_NNTP_ARTICLE_RESULTS_H

#include <utility>

#include "ArticleQueue.h"
#include "CompletionQueue.h"
#include "GuardedCall.h"
#include "LeaseState.h"

namespace network::nntp
{

// Copies the job's fields and the servers it already failed on, which the owner needs to retry it elsewhere.
inline ArticleResult MakeArticleResult(const Pending& pending, int serverId, const ArticleReport& report)
{
	return ArticleResult{pending.job.fileId, pending.job.messageId, serverId, report, pending.job.token,
						 pending.task.failedServers};
}

inline ArticleResult CanceledArticleResult(const Pending& pending, int serverId = 0)
{
	ArticleResult result = MakeArticleResult(pending, serverId, CanceledReport());
	result.attempts = pending.attempts;
	result.wireBytes = pending.wireBytes;
	return result;
}

inline void PushResultBestEffort(CompletionQueue& completions, ArticleResult result) noexcept
{
	RunGuarded("result publish", [&] { completions.Push(std::move(result)); });
}

}

#endif // NETWORK_NNTP_ARTICLE_RESULTS_H
