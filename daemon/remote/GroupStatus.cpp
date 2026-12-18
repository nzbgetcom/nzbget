/*
 *  This file is part of nzbget. See <https://nzbget.com>.
 *
 *  Copyright (C) 2007-2019 Andrey Prygunkov <hugbug@users.sourceforge.net>
 *  Copyright (C) 2023-2026 Denis <denis@nzbget.com>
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

#include <iterator>

#include "GroupStatus.h"
#include "DownloadInfo.h"

namespace remote
{

namespace
{

const char* PostStageName(PostInfo::EStage stage)
{
	static constexpr const char* NAMES[] = {"PP_QUEUED", "LOADING_PARS", "VERIFYING_SOURCES", "REPAIRING",
		"VERIFYING_REPAIRED", "RENAMING", "RENAMING", "UNPACKING", "MOVING", "MOVING", "POST_UNPACK_RENAMING",
		"EXECUTING_SCRIPT", "PP_FINISHED", "POST_DOWNLOAD_RENAMING"};
	static_assert(std::size(NAMES) == PostInfo::ptPostDownloadRenaming + 1, "one name for each post stage");
	return NAMES[stage];
}

} // namespace

const char* GroupStatus(NzbInfo& nzbInfo, const GroupStatusContext& context)
{
	if (PostInfo* postInfo = nzbInfo.GetPostInfo())
	{
		if (context.queueScript != QueueScript::None)
		{
			return context.queueScript == QueueScript::Executing ? "QS_EXECUTING" : "QS_QUEUED";
		}
		if (nzbInfo.GetDirectUnpackStatus() == NzbInfo::nsRunning)
		{
			return "UNPACKING";
		}
		return PostStageName(postInfo->GetStage());
	}

	if (nzbInfo.GetActiveDownloads() > 0)
	{
		return nzbInfo.GetKind() == NzbInfo::nkUrl ? "FETCHING" : "DOWNLOADING";
	}
	if (nzbInfo.GetPausedSize() > 0 && nzbInfo.GetRemainingSize() == nzbInfo.GetPausedSize())
	{
		return "PAUSED";
	}
	return "QUEUED";
}

} // namespace remote
