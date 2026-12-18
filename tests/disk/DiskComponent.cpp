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

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <stdexcept>
#include <thread>
#include <vector>

#include "DiskComponent.h"

BOOST_AUTO_TEST_SUITE(DiskComponentSuite)

using namespace std::chrono_literals;
namespace asio = boost::asio;

namespace
{

// Queues no-op ops until the lane's channel is full, so the next Send has to wait.
void FillLane(disk::DiskComponent& disk, size_t lane)
{
	while (disk.TrySend(lane, [] {}))
	{
	}
}

// Holds a lane's consumer in an op until Release().
class BusyLane
{
public:
	BusyLane(disk::DiskComponent& disk, size_t lane) : m_release(std::make_shared<std::promise<void>>())
	{
		auto started = std::make_shared<std::promise<void>>();
		std::future<void> running = started->get_future();
		std::shared_future<void> gate = m_release->get_future().share();
		BOOST_REQUIRE(disk.TrySend(lane,
								   [started, gate]
								   {
									   started->set_value();
									   gate.wait();
								   }));
		running.wait();
	}
	~BusyLane() { Release(); }

	void Release()
	{
		if (!m_released.exchange(true))
		{
			m_release->set_value();
		}
	}
	bool Released() const { return m_released.load(); }

private:
	std::shared_ptr<std::promise<void>> m_release;
	std::atomic<bool> m_released{false};
};

// Counts copies: each copy is an allocation per chunk.
struct CountingOp
{
	explicit CountingOp(std::shared_ptr<std::atomic<int>> counter) : copies(std::move(counter)) {}
	CountingOp(const CountingOp& other) : copies(other.copies) { ++*copies; }
	CountingOp(CountingOp&&) noexcept = default;
	CountingOp& operator=(const CountingOp&) = delete;
	CountingOp& operator=(CountingOp&&) = delete;
	void operator()() const {}

	std::shared_ptr<std::atomic<int>> copies;
};

} // namespace

BOOST_AUTO_TEST_CASE(DiskComponent_ArticleOpsRunInOrderOnOneLane)
{
	async::ExecutorPool pool(2);
	disk::DiskComponent disk(pool, 4);
	std::mutex mutex;
	std::vector<int> order;
	std::vector<std::thread::id> threads;
	const size_t lane = disk.AssignLane();

	asio::io_context ctx;
	asio::co_spawn(
		ctx,
		[&]() -> async::Awaitable<void>
		{
			for (int i = 0; i < 5; ++i)
			{
				const bool sent = co_await disk.Send(lane,
													 [&, i]
													 {
														 std::lock_guard<std::mutex> lock(mutex);
														 order.push_back(i);
														 threads.push_back(std::this_thread::get_id());
													 });
				BOOST_CHECK(sent);
			}
		},
		asio::detached);
	ctx.run();
	disk.Stop();

	BOOST_CHECK(order == std::vector<int>({0, 1, 2, 3, 4}));
	BOOST_CHECK(std::all_of(threads.begin(), threads.end(), [&](std::thread::id id) { return id == threads.front(); }));
}

BOOST_AUTO_TEST_CASE(DiskComponent_SendReturnsWithoutWaitingWhileLaneHasRoom)
{
	async::ExecutorPool pool(1);
	disk::DiskComponent disk(pool, 2);
	BusyLane busy(disk, 0);
	std::vector<bool> releasedAtReturn;

	asio::io_context ctx;
	asio::steady_timer watchdog(ctx, 2s); // a waiting send would hang the test
	watchdog.async_wait([&busy](const async::ErrorCode&) { busy.Release(); });
	asio::co_spawn(
		ctx,
		[&]() -> async::Awaitable<void>
		{
			for (int i = 0; i < 3; ++i)
			{
				const bool sent = co_await disk.Send(0, [] {});
				BOOST_CHECK(sent);
				releasedAtReturn.push_back(busy.Released());
			}
			watchdog.cancel();
		},
		asio::detached);
	ctx.run();
	busy.Release();
	disk.Stop();

	BOOST_CHECK(releasedAtReturn == std::vector<bool>({false, false, false}));
}

BOOST_AUTO_TEST_CASE(DiskComponent_SendWaitsWhileLaneIsFullAndWakesWhenFreed)
{
	async::ExecutorPool pool(1);
	disk::DiskComponent disk(pool, 1);
	BusyLane busy(disk, 0);
	FillLane(disk, 0);
	std::vector<bool> releasedAtReturn;

	asio::io_context ctx;
	asio::steady_timer release(ctx, 300ms);
	release.async_wait([&busy](const async::ErrorCode&) { busy.Release(); });
	asio::co_spawn(
		ctx,
		[&]() -> async::Awaitable<void>
		{
			for (int i = 0; i < 3; ++i)
			{
				const bool sent = co_await disk.Send(0, [] {});
				BOOST_CHECK(sent);
				releasedAtReturn.push_back(busy.Released());
			}
			release.cancel();
		},
		asio::detached);
	ctx.run();
	disk.Stop();

	// A full lane holds every send until the busy op is released.
	BOOST_CHECK(releasedAtReturn == std::vector<bool>({true, true, true}));
}

// A send waiting for room when Stop begins is queued and drained by Stop: its op runs and its send returns true.
BOOST_AUTO_TEST_CASE(DiskComponent_StopDrainsSendThatWasWaiting)
{
	async::ExecutorPool pool(1);
	disk::DiskComponent disk(pool, 1);
	BusyLane busy(disk, 0);
	std::mutex mutex;
	std::vector<int> ran;
	std::vector<bool> sent;
	std::promise<void> waitingPromise;
	std::future<void> waiting = waitingPromise.get_future();

	asio::io_context ctx;
	asio::steady_timer release(ctx, 300ms);
	release.async_wait([&busy](const async::ErrorCode&) { busy.Release(); });
	asio::co_spawn(
		ctx,
		[&]() -> async::Awaitable<void>
		{
			for (int i = 0; i < 3; ++i)
			{
				if (i == 2)
				{
					// Runs on ctx only after the third send suspends: it then waits for room.
					asio::post(ctx, [&waitingPromise] { waitingPromise.set_value(); });
				}
				sent.push_back(co_await disk.Send(0,
												  [&, i]
												  {
													  std::lock_guard<std::mutex> lock(mutex);
													  ran.push_back(i);
												  }));
			}
			release.cancel();
		},
		asio::detached);
	std::thread stopper(
		[&disk, &waiting]
		{
			waiting.wait();
			disk.Stop();
		});
	ctx.run();
	stopper.join();

	BOOST_CHECK(sent == std::vector<bool>({true, true, true}));
	BOOST_CHECK(ran == std::vector<int>({0, 1, 2}));
}

// The completion of a send started after Stop runs after the component is gone: touching it there is a
// use-after-free, which only ASan reports.
BOOST_AUTO_TEST_CASE(DiskComponent_SendAfterStopDoesNotOutliveComponent)
{
	async::ExecutorPool pool(1);
	auto disk = std::make_unique<disk::DiskComponent>(pool, 1);
	disk->Stop();
	bool sent = true;

	asio::io_context ctx;
	asio::co_spawn(ctx, [&]() -> async::Awaitable<void> { sent = co_await disk->Send(0, [] {}); }, asio::detached);
	ctx.run_one(); // the send suspends; its closed-lane completion is queued on ctx
	disk.reset();
	ctx.run();

	BOOST_CHECK(!sent);
}

// Covers the fast path and the wait path: ops are moved into the lane, never copied.
BOOST_AUTO_TEST_CASE(DiskComponent_SendMovesOperationIntoLane)
{
	async::ExecutorPool pool(1);
	disk::DiskComponent disk(pool, 1);
	BusyLane busy(disk, 0);
	auto copies = std::make_shared<std::atomic<int>>(0);

	asio::io_context ctx;
	asio::steady_timer release(ctx, 300ms);
	release.async_wait([&busy](const async::ErrorCode&) { busy.Release(); });
	asio::co_spawn(
		ctx,
		[&]() -> async::Awaitable<void>
		{
			// Fast path: the lane has room while busy is held, so the send returns before the release.
			const bool roomSent = co_await disk.Send(0, CountingOp(copies));
			BOOST_CHECK(roomSent);
			BOOST_CHECK(!busy.Released());
			FillLane(disk, 0);
			// Wait path: the full lane holds this send until the release.
			const bool waitedSent = co_await disk.Send(0, CountingOp(copies));
			BOOST_CHECK(waitedSent);
			BOOST_CHECK(busy.Released());
			release.cancel();
		},
		asio::detached);
	ctx.run();
	busy.Release();
	disk.Stop();

	BOOST_CHECK_EQUAL(copies->load(), 0);
}

BOOST_AUTO_TEST_CASE(DiskComponent_TrySendFailsWhenLaneIsFull)
{
	async::ExecutorPool pool(1);
	disk::DiskComponent disk(pool, 1);
	BusyLane busy(disk, 0);

	const size_t capacity = disk::DiskComponent::ChannelCapacity(1, 1);
	for (size_t i = 0; i < capacity; ++i)
	{
		BOOST_REQUIRE(disk.TrySend(0, [] {}));
	}
	BOOST_CHECK(!disk.TrySend(0, [] {}));
	busy.Release();
	disk.Stop();
}

BOOST_AUTO_TEST_CASE(DiskComponent_AssignLaneFollowsLowestDepth)
{
	async::ExecutorPool pool(2);
	disk::DiskComponent disk(pool, 4);
	BusyLane busy(disk, 0);

	BOOST_CHECK_EQUAL(disk.AssignLane(), 1u);
	BOOST_CHECK_EQUAL(disk.AssignLane(), 1u);
	busy.Release();
	disk.Stop();
}

BOOST_AUTO_TEST_CASE(DiskComponent_OperationThatThrowsDoesNotStopLane)
{
	async::ExecutorPool pool(1);
	disk::DiskComponent disk(pool, 4);
	std::atomic<int> ran{0};

	BOOST_CHECK(disk.TrySend(0, [] { throw std::runtime_error("write failed"); }));
	BOOST_CHECK(disk.TrySend(0, [&ran] { ++ran; }));
	disk.Stop();

	BOOST_CHECK_EQUAL(ran.load(), 1);
}

BOOST_AUTO_TEST_CASE(DiskComponent_ThrowingOperationsDoNotStopTheLane)
{
	async::ExecutorPool pool(1);
	disk::DiskComponent disk(pool, 4);
	std::atomic<int> ran{0};

	BOOST_CHECK(disk.TrySend(0, [] { throw std::runtime_error("write failed"); }));
	BOOST_CHECK(disk.TrySend(0, [] { throw std::bad_alloc(); }));
	BOOST_CHECK(disk.TrySend(0, [] { throw 1; }));
	BOOST_CHECK(disk.TrySend(0, [&ran] { ++ran; }));
	disk.Stop();

	BOOST_CHECK_EQUAL(ran.load(), 1);
}

BOOST_AUTO_TEST_CASE(DiskComponent_RefusesWorkAfterStop)
{
	async::ExecutorPool pool(1);
	disk::DiskComponent disk(pool, 4);
	disk.Stop();
	std::atomic<int> ran{0};

	BOOST_CHECK(!disk.TrySend(0, [&ran] { ++ran; }));
	bool sent = true;
	asio::io_context ctx;
	asio::co_spawn(
		ctx, [&]() -> async::Awaitable<void> { sent = co_await disk.Send(0, [&ran] { ++ran; }); }, asio::detached);
	ctx.run();

	BOOST_CHECK(!sent);
	BOOST_CHECK_EQUAL(ran.load(), 0);
}

BOOST_AUTO_TEST_CASE(DiskComponent_ChannelCapacityCoversTwoSlotsPerConnection)
{
	BOOST_CHECK_EQUAL(disk::DiskComponent::ChannelCapacity(150, 4), 75u);
	BOOST_CHECK_EQUAL(disk::DiskComponent::ChannelCapacity(150, 1), 300u);
	BOOST_CHECK_EQUAL(disk::DiskComponent::ChannelCapacity(1, 8), 1u);
	BOOST_CHECK_EQUAL(disk::DiskComponent::ChannelCapacity(0, 4), 1u);
}

BOOST_AUTO_TEST_CASE(DiskComponent_ChannelCapacityDoesNotOverflow)
{
	constexpr size_t LIMIT = std::numeric_limits<size_t>::max();
	BOOST_CHECK_EQUAL(disk::DiskComponent::ChannelCapacity(LIMIT / 2 + 1, 1), LIMIT);
	BOOST_CHECK_EQUAL(disk::DiskComponent::ChannelCapacity(LIMIT, 3), LIMIT / 3);
}

BOOST_AUTO_TEST_SUITE_END()
