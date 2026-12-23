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
#include <future>
#include <stdexcept>
#include <thread>
#include <vector>

#include "Async.h"

using namespace async;

BOOST_AUTO_TEST_SUITE(AsyncTest)

BOOST_AUTO_TEST_CASE(ExecutorPool_ZeroThreads_Throw)
{
	BOOST_CHECK_THROW(ExecutorPool{0}, std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(ExecutorPool_NextRotatesShards)
{
	ExecutorPool pool{3};
	auto* a = &asio::query(pool.Next(), asio::execution::context);
	auto* b = &asio::query(pool.Next(), asio::execution::context);
	auto* c = &asio::query(pool.Next(), asio::execution::context);
	BOOST_CHECK(a != b);
	BOOST_CHECK(b != c);
	BOOST_CHECK(a != c);
	BOOST_CHECK(&asio::query(pool.Next(), asio::execution::context) == a);
}

BOOST_AUTO_TEST_CASE(ExecutorPool_AtWrapsAroundSize)
{
	ExecutorPool pool{3};
	auto contextOf = [&pool](size_t index) { return &asio::query(pool.At(index), asio::execution::context); };

	BOOST_CHECK_EQUAL(pool.Size(), 3U);
	BOOST_CHECK(contextOf(0) == contextOf(3));
	BOOST_CHECK(contextOf(1) == contextOf(4));
	BOOST_CHECK(contextOf(0) != contextOf(1));
}

BOOST_AUTO_TEST_CASE(ExecutorPool_PostedWorkRuns)
{
	ExecutorPool pool{2};
	std::promise<void> done;
	auto fut = done.get_future();

	asio::post(pool.Next(), [&done] { done.set_value(); });

	BOOST_REQUIRE(fut.wait_for(std::chrono::seconds{2}) == std::future_status::ready);
}

// A throwing handler ends one run() pass; the shard recovers and still runs the work queued after it.
BOOST_AUTO_TEST_CASE(ExecutorPool_ThrowingHandlerKeepsShardRunning)
{
	ExecutorPool pool{1};
	asio::post(pool.Next(), [] { throw std::runtime_error("boom"); });
	std::promise<void> done;
	std::future<void> marker = done.get_future();
	asio::post(pool.Next(), [&done] { done.set_value(); });

	BOOST_REQUIRE(marker.wait_for(std::chrono::seconds{2}) == std::future_status::ready);
}

// Serialization without executors rests on this: each executor runs on one thread, and no two executors share one.
BOOST_AUTO_TEST_CASE(ExecutorPool_EachExecutorRunsOnOneThread)
{
	constexpr size_t EXECUTORS = 3;
	constexpr int TASKS_PER_EXECUTOR = 200;
	ExecutorPool pool{EXECUTORS};

	// Each slot is written only by its own executor, so it needs no lock; a second thread would show as a mismatch.
	std::vector<std::thread::id> owner(EXECUTORS);
	std::vector<std::atomic<int>> active(EXECUTORS);
	std::atomic<bool> mismatch{false};
	std::atomic<bool> overlapped{false};
	std::atomic<int> remaining{static_cast<int>(EXECUTORS) * TASKS_PER_EXECUTOR};
	std::promise<void> finished;
	std::future<void> done = finished.get_future();

	for (size_t index = 0; index < EXECUTORS; ++index)
	{
		for (int n = 0; n < TASKS_PER_EXECUTOR; ++n)
		{
			asio::post(pool.At(index), [&, index]
			{
				if (active[index].fetch_add(1) != 0)
				{
					overlapped = true;
				}
				const std::thread::id self = std::this_thread::get_id();
				if (owner[index] == std::thread::id{})
				{
					owner[index] = self;
				}
				else if (owner[index] != self)
				{
					mismatch = true;
				}
				active[index].fetch_sub(1);
				if (remaining.fetch_sub(1) == 1)
				{
					finished.set_value();
				}
			});
		}
	}

	BOOST_REQUIRE(done.wait_for(std::chrono::seconds{5}) == std::future_status::ready);
	BOOST_CHECK(!mismatch);
	BOOST_CHECK(!overlapped);
	for (size_t i = 0; i < EXECUTORS; ++i)
	{
		for (size_t j = i + 1; j < EXECUTORS; ++j)
		{
			BOOST_CHECK(owner[i] != owner[j]);
		}
	}
}

BOOST_AUTO_TEST_CASE(ExecutorPool_StopIsIdempotentAndJoins)
{
	ExecutorPool pool{2};
	pool.Stop();
	BOOST_CHECK_NO_THROW(pool.Stop());
}

BOOST_AUTO_TEST_SUITE_END()