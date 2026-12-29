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

#ifndef NETWORK_NNTP_ARTICLE_SERVICE_H
#define NETWORK_NNTP_ARTICLE_SERVICE_H

#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <vector>

#include "ArticleQueue.h"
#include "CompletionQueue.h"
#include "NntpTypes.h"

namespace network::nntp
{

/// Queue-facing NNTP operations. Administrative operations such as SetServers and TestServer stay concrete.
class ArticleService
{
public:
	virtual ~ArticleService() = default;

	virtual void SetProgressListener(std::function<void()> listener) = 0;
	virtual bool Submit(ArticleJob job) = 0;
	virtual size_t Capacity() const = 0;
	/// True when at least one configured server can take work: enabled, with connections, and not over its quota.
	virtual bool HasUsableServer() const = 0;
	/// False while the server refuses dials and is paced: work for it waits, and the other servers keep serving.
	virtual bool ServerMayDial(int serverId) const = 0;
	virtual void CancelFile(int64_t fileId) = 0;
	virtual void CancelFiles(std::span<const int64_t> fileIds) = 0;
	/// Returns the waiting jobs of the files to the owner; running articles are left to finish.
	virtual void WithdrawFiles(std::span<const int64_t> fileIds) = 0;
	/// Drops cancel markers of a finished file so the marker table does not grow with the session.
	virtual void ForgetFile(int64_t fileId) = 0;
	virtual void SetSpeedLimit(size_t bytesPerSecond) = 0;
	virtual void SetPaused(bool paused, bool tempPaused) = 0;
	virtual void SetAdmission(Admission admission) = 0;
	virtual std::vector<ArticleResult> TakeCompletions() = 0;
};

} // namespace network::nntp

#endif // NETWORK_NNTP_ARTICLE_SERVICE_H
