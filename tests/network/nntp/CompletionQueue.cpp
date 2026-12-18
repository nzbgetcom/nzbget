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

#include "CompletionQueue.h"
#include <atomic>
#include <boost/test/unit_test.hpp>
#include <thread>
#include <vector>

BOOST_AUTO_TEST_SUITE(CompletionQueueSuite)

static network::nntp::ArticleResult Result(int64_t fileId, const char* messageId)
{
	network::nntp::ArticleResult result;
	result.fileId = fileId;
	result.messageId = messageId;
	return result;
}

BOOST_AUTO_TEST_CASE(CompletionQueue_DrainOnEmptyReturnsNothing)
{
	network::nntp::CompletionQueue queue;
	BOOST_CHECK(queue.Drain().empty());
}

BOOST_AUTO_TEST_CASE(CompletionQueue_DrainReturnsResultsInPushOrderAndEmptiesQueue)
{
	network::nntp::CompletionQueue queue;
	queue.Push(Result(1, "a@x"));
	queue.Push(Result(2, "b@x"));

	auto drained = queue.Drain();
	BOOST_REQUIRE_EQUAL(drained.size(), 2U);
	BOOST_CHECK_EQUAL(drained[0].messageId, "a@x");
	BOOST_CHECK_EQUAL(drained[1].fileId, 2);
	BOOST_CHECK(queue.Drain().empty());
}

BOOST_AUTO_TEST_CASE(CompletionQueue_PushCallsWakeupOncePerResult)
{
	std::atomic<int> wakeups{0};
	network::nntp::CompletionQueue queue([&] { wakeups++; });
	queue.Push(Result(1, "a@x"));
	queue.Push(Result(1, "b@x"));
	BOOST_CHECK_EQUAL(wakeups.load(), 2);
}

BOOST_AUTO_TEST_CASE(CompletionQueue_ConcurrentPushKeepsEveryResult)
{
	constexpr int THREADS = 4;
	constexpr int PER_THREAD = 1000;
	network::nntp::CompletionQueue queue;

	std::vector<std::thread> producers;
	for (int t = 0; t < THREADS; t++)
	{
		producers.emplace_back(
			[&queue]
			{
				for (int i = 0; i < PER_THREAD; i++)
				{
					queue.Push(Result(1, "m@x"));
				}
			});
	}
	for (auto& producer : producers)
	{
		producer.join();
	}

	BOOST_CHECK_EQUAL(queue.Drain().size(), static_cast<size_t>(THREADS * PER_THREAD));
}

BOOST_AUTO_TEST_SUITE_END()
