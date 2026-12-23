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

#include <atomic>
#include <memory>
#include <utility>

#include "ArticleResults.h"
#include "ArticleSettle.h"

using namespace network;
using namespace network::nntp;

BOOST_AUTO_TEST_SUITE(NetworkTest)

namespace
{

ArticleResult FinishedResult()
{
	ArticleResult result;
	result.fileId = 3;
	result.messageId = "a@b";
	result.report.outcome = ArticleOutcome::Ok;
	result.report.error = Error::None;
	return result;
}

std::shared_ptr<CompletionQueue> MakeCompletions(CompletionQueue::Wakeup wakeup = {})
{
	return std::make_shared<CompletionQueue>(std::move(wakeup));
}

} // namespace

BOOST_AUTO_TEST_CASE(ArticleSettle_HoldThenWrittenPublishesFinished)
{
	auto completions = MakeCompletions();
	ArticleSettle settle;
	settle.Hold(FinishedResult(), completions);
	BOOST_CHECK(completions->Drain().empty());
	settle.Settle(true);
	const auto published = completions->Drain();
	BOOST_REQUIRE_EQUAL(published.size(), 1U);
	BOOST_CHECK(published[0].report.outcome == ArticleOutcome::Ok);
	BOOST_CHECK_EQUAL(published[0].fileId, 3);
}

BOOST_AUTO_TEST_CASE(ArticleSettle_HoldThenFailedPublishesFailure)
{
	auto completions = MakeCompletions();
	ArticleSettle settle;
	settle.Hold(FinishedResult(), completions);
	settle.Settle(false);
	const auto published = completions->Drain();
	BOOST_REQUIRE_EQUAL(published.size(), 1U);
	BOOST_CHECK(published[0].report.outcome == ArticleOutcome::Failed);
	BOOST_CHECK(published[0].report.error == Error::DiskWriteFailed);
}

// A write that fails after the download is a retry, which must still avoid the servers the article already failed on.
BOOST_AUTO_TEST_CASE(ArticleSettle_FailedWriteKeepsTriedServers)
{
	Pending pending;
	pending.job.messageId = "a@b";
	pending.task.failedServers = {1, 2};
	auto completions = MakeCompletions();
	ArticleSettle settle;
	settle.Hold(MakeArticleResult(pending, 3, FinishedResult().report), completions);
	settle.Settle(false);
	const auto published = completions->Drain();
	BOOST_REQUIRE_EQUAL(published.size(), 1U);
	BOOST_CHECK(published[0].triedServers == std::vector<int>({1, 2}));
}

BOOST_AUTO_TEST_CASE(ArticleSettle_SettledBeforeHoldPublishesAtHold)
{
	auto completions = MakeCompletions();
	ArticleSettle settle;
	settle.Settle(false);
	settle.Hold(FinishedResult(), completions);
	const auto published = completions->Drain();
	BOOST_REQUIRE_EQUAL(published.size(), 1U);
	BOOST_CHECK(published[0].report.outcome == ArticleOutcome::Failed);
}

BOOST_AUTO_TEST_CASE(ArticleSettle_PublishesExactlyOnce)
{
	auto completions = MakeCompletions();
	ArticleSettle settle;
	settle.Hold(FinishedResult(), completions);
	settle.Settle(true);
	settle.Settle(false);
	BOOST_CHECK_EQUAL(completions->Drain().size(), 1U);
}

// The component may be gone before the disk side settles: the held settlement still has a live queue to publish to.
BOOST_AUTO_TEST_CASE(ArticleSettle_LateSettlementOutlivesTheComponentQueueOwner)
{
	std::atomic<int> wakeups{0};
	auto completions = MakeCompletions(
		[&wakeups]
		{
			++wakeups;
		});
	ArticleSettle settle;
	settle.Hold(FinishedResult(), completions);
	completions.reset();
	BOOST_CHECK_NO_THROW(settle.Settle(true));
	BOOST_CHECK_EQUAL(wakeups.load(), 1);
}

BOOST_AUTO_TEST_SUITE_END()
