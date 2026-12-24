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
#include <cstdlib>
#include <new>
#include <thread>
#include <vector>

#include "ArticleQueue.h"
#include "CompletionQueue.h"
#include "LeaseState.h"

// The sanitizers bring their own operator new, so the fault injection is left out of their builds.
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define NZBGET_SANITIZED
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define NZBGET_SANITIZED
#endif
#endif

#ifndef NZBGET_SANITIZED

namespace
{
thread_local bool failAllocations = false;
}

void* operator new(std::size_t size)
{
	if (!failAllocations)
	{
		if (void* memory = std::malloc(size ? size : 1))
		{
			return memory;
		}
	}
	throw std::bad_alloc();
}
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }

#endif // NZBGET_SANITIZED

BOOST_AUTO_TEST_SUITE(NetworkTest)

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

#ifndef NZBGET_SANITIZED

namespace
{

using namespace network;
using namespace network::nntp;

struct NoMemory
{
	NoMemory() { failAllocations = true; }
	~NoMemory() { failAllocations = false; }
};

Pending PendingArticle(uint64_t token)
{
	Pending pending;
	pending.job.token = token;
	// Longer than a string keeps inline, so that copying it would allocate.
	pending.job.messageId = "a-message-id-that-is-much-too-long-for-the-inline-buffer@example.com";
	pending.task.failedServers = {1};
	pending.attempts = {{1, false}};
	return pending;
}

void PublishWithoutMemory(CompletionQueue& completions, Pending pending)
{
	NoMemory noMemory;
	completions.Push(TakeResult(std::move(pending), 2, ReportOf(ArticleOutcome::Failed, Error::ResourceExhausted)));
}

} // namespace

// A result that cannot be published leaves its article running until a restart.
BOOST_AUTO_TEST_CASE(CompletionQueue_ReservedResultPublishesWithoutMemory)
{
	CompletionQueue completions;
	completions.Reserve();
	completions.Reserve();
	Pending first = PendingArticle(1);
	Pending second = PendingArticle(2);

	PublishWithoutMemory(completions, std::move(first));
	const auto drainedFirst = completions.Drain();
	// The room for the second result outlives the drain.
	PublishWithoutMemory(completions, std::move(second));
	const auto drainedSecond = completions.Drain();

	BOOST_REQUIRE_EQUAL(drainedFirst.size(), 1u);
	BOOST_REQUIRE_EQUAL(drainedSecond.size(), 1u);
	BOOST_CHECK_EQUAL(drainedSecond[0].token, 2u);
	BOOST_CHECK_EQUAL(drainedSecond[0].serverId, 2);
	BOOST_CHECK(!drainedSecond[0].messageId.empty());
	BOOST_CHECK(drainedSecond[0].triedServers == std::vector<int>({1}));
	BOOST_CHECK_EQUAL(drainedSecond[0].attempts.size(), 1u);
}

#endif // NZBGET_SANITIZED

BOOST_AUTO_TEST_SUITE_END()
