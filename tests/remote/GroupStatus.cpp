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

#include <boost/test/unit_test.hpp>

#include "DownloadInfo.h"
#include "GroupStatus.h"

BOOST_AUTO_TEST_SUITE(GroupStatusSuite)

namespace
{

// A group with no files; paused and remaining sizes are set by the caller.
std::unique_ptr<NzbInfo> MakeGroup(int64_t pausedSize, int64_t remainingSize)
{
	auto nzbInfo = std::make_unique<NzbInfo>();
	nzbInfo->SetRemainingSize(remainingSize);
	nzbInfo->SetPausedSize(pausedSize);
	return nzbInfo;
}

}

BOOST_AUTO_TEST_CASE(GroupStatus_IdleGroupIsQueued)
{
	auto nzbInfo = MakeGroup(0, 200);
	BOOST_CHECK_EQUAL(remote::GroupStatus(*nzbInfo, {}), std::string("QUEUED"));
}

BOOST_AUTO_TEST_CASE(GroupStatus_ActiveDownloadIsDownloading)
{
	auto nzbInfo = MakeGroup(0, 200);
	nzbInfo->SetActiveDownloads(1);
	BOOST_CHECK_EQUAL(remote::GroupStatus(*nzbInfo, {}), std::string("DOWNLOADING"));
}

BOOST_AUTO_TEST_CASE(GroupStatus_UrlFetchIsFetching)
{
	auto nzbInfo = MakeGroup(0, 200);
	nzbInfo->SetKind(NzbInfo::nkUrl);
	nzbInfo->SetActiveDownloads(1);
	BOOST_CHECK_EQUAL(remote::GroupStatus(*nzbInfo, {}), std::string("FETCHING"));
}

// An active download wins over the paused check: a group whose remaining files are all paused shows DOWNLOADING while
// one of its articles still runs.
BOOST_AUTO_TEST_CASE(GroupStatus_ActiveDownloadBeatsPausedGroup)
{
	auto nzbInfo = MakeGroup(200, 200);
	nzbInfo->SetActiveDownloads(1);
	BOOST_CHECK_EQUAL(remote::GroupStatus(*nzbInfo, {}), std::string("DOWNLOADING"));
}

BOOST_AUTO_TEST_CASE(GroupStatus_AllRemainingFilesPausedIsPaused)
{
	auto nzbInfo = MakeGroup(200, 200);
	BOOST_CHECK_EQUAL(remote::GroupStatus(*nzbInfo, {}), std::string("PAUSED"));
}

// Only some files paused: the group still downloads its other files.
BOOST_AUTO_TEST_CASE(GroupStatus_PartiallyPausedStillDownloads)
{
	auto nzbInfo = MakeGroup(100, 200);
	nzbInfo->SetActiveDownloads(1);
	BOOST_CHECK_EQUAL(remote::GroupStatus(*nzbInfo, {}), std::string("DOWNLOADING"));
}

BOOST_AUTO_TEST_CASE(GroupStatus_QueueScriptJobShowsItsState)
{
	auto nzbInfo = MakeGroup(0, 200);
	nzbInfo->EnterPostProcess();
	BOOST_CHECK_EQUAL(remote::GroupStatus(*nzbInfo, {.queueScript = remote::QueueScript::Executing}),
		std::string("QS_EXECUTING"));
	BOOST_CHECK_EQUAL(remote::GroupStatus(*nzbInfo, {.queueScript = remote::QueueScript::Queued}),
		std::string("QS_QUEUED"));
}

// A post-processing group takes the stage name over any download state.
BOOST_AUTO_TEST_CASE(GroupStatus_PostProcessingStageWinsOverDownloadState)
{
	auto nzbInfo = MakeGroup(0, 0);
	nzbInfo->EnterPostProcess();
	nzbInfo->GetPostInfo()->SetStage(PostInfo::ptRepairing);
	nzbInfo->SetActiveDownloads(1);
	BOOST_CHECK_EQUAL(remote::GroupStatus(*nzbInfo, {}), std::string("REPAIRING"));
}

BOOST_AUTO_TEST_SUITE_END()
