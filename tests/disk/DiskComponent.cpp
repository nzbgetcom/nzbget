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

#include <boost/asio/bind_cancellation_slot.hpp>
#include <boost/asio/cancellation_signal.hpp>
#include <boost/asio/cancellation_type.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "daemon/async/WorkerService.h"
#include "DiskComponent.h"

BOOST_AUTO_TEST_SUITE(DiskTest)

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

	constexpr size_t LIMIT = std::numeric_limits<size_t>::max();
	BOOST_CHECK_EQUAL(disk::DiskComponent::ChannelCapacity(LIMIT / 2 + 1, 1), LIMIT);
	BOOST_CHECK_EQUAL(disk::DiskComponent::ChannelCapacity(LIMIT, 3), LIMIT / 3);
}

BOOST_AUTO_TEST_CASE(DiskComponent_RunExecutesOnDiskWorkerNotCaller)
{
	async::ExecutorPool pool(1);
	disk::DiskComponent disk(pool, 1);
	async::WorkerService& service = disk;
	const std::thread::id caller = std::this_thread::get_id();
	auto workerPromise = std::make_shared<std::promise<std::thread::id>>();
	std::future<std::thread::id> worker = workerPromise->get_future();
	bool ran = false;

	asio::io_context ctx;
	asio::co_spawn(
		ctx,
		[&]() -> async::Awaitable<void>
		{
			ran = co_await service.Run([workerPromise] { workerPromise->set_value(std::this_thread::get_id()); });
		},
		asio::detached);
	ctx.run();
	disk.Stop();

	BOOST_REQUIRE(worker.wait_for(2s) == std::future_status::ready);
	const std::thread::id workerThread = worker.get();
	BOOST_CHECK(ran);
	BOOST_CHECK(workerThread != caller);
	BOOST_CHECK(workerThread != std::this_thread::get_id());
}

BOOST_AUTO_TEST_CASE(DiskComponent_RunWaitsWhileLaneIsFullAndWakesWhenFreed)
{
	async::ExecutorPool pool(1);
	disk::DiskComponent disk(pool, 1);
	async::WorkerService& service = disk;
	BusyLane busy(disk, 0);
	FillLane(disk, 0);

	std::atomic<bool> returned{false};
	std::atomic<bool> ran{false};
	std::atomic<bool> result{false};
	std::atomic<bool> returnedAtCheck{true};
	std::atomic<bool> ranAtCheck{true};

	asio::io_context ctx;
	asio::steady_timer check(ctx, 100ms);
	check.async_wait(
		[&](const async::ErrorCode& ec)
		{
			if (!ec)
			{
				returnedAtCheck = returned.load();
				ranAtCheck = ran.load();
			}
		});
	asio::steady_timer release(ctx, 250ms);
	release.async_wait(
		[&busy](const async::ErrorCode& ec)
		{
			if (!ec)
			{
				busy.Release();
			}
		});
	asio::co_spawn(
		ctx,
		[&]() -> async::Awaitable<void>
		{
			result = co_await service.Run([&ran] { ran = true; });
			returned = true;
		},
		asio::detached);
	ctx.run();
	disk.Stop();

	BOOST_CHECK(!returnedAtCheck.load());
	BOOST_CHECK(!ranAtCheck.load());
	BOOST_CHECK(result.load());
	BOOST_CHECK(returned.load());
	BOOST_CHECK(ran.load());
	BOOST_CHECK(busy.Released());
}

BOOST_AUTO_TEST_CASE(DiskComponent_RunAfterStopReturnsFalseWithoutRunningWork)
{
	async::ExecutorPool pool(1);
	disk::DiskComponent disk(pool, 1);
	async::WorkerService& service = disk;
	disk.Stop();
	bool ran = false;
	bool result = true;

	asio::io_context ctx;
	asio::co_spawn(
		ctx,
		[&]() -> async::Awaitable<void>
		{
			result = co_await service.Run([&ran] { ran = true; });
		},
		asio::detached);
	ctx.run();

	BOOST_CHECK(!result);
	BOOST_CHECK(!ran);
}

BOOST_AUTO_TEST_CASE(DiskComponent_RunPropagatesWorkException)
{
	async::ExecutorPool pool(1);
	disk::DiskComponent disk(pool, 1);
	async::WorkerService& service = disk;
	bool threw = false;
	std::string message;
	bool second = false;
	int ran = 0;

	asio::io_context ctx;
	asio::co_spawn(
		ctx,
		[&]() -> async::Awaitable<void>
		{
			try
			{
				co_await service.Run([] { throw std::runtime_error("worker failed"); });
			}
			catch (const std::runtime_error& e)
			{
				threw = true;
				message = e.what();
			}
			second = co_await service.Run([&ran] { ++ran; });
		},
		asio::detached);
	ctx.run();
	disk.Stop();

	BOOST_CHECK(threw);
	BOOST_CHECK_EQUAL(message, "worker failed");
	BOOST_CHECK(second);
	BOOST_CHECK_EQUAL(ran, 1);
}

BOOST_AUTO_TEST_CASE(DiskComponent_RunCancellationAndRefusalRestoreLaneDepth)
{
	async::ExecutorPool pool(2);
	disk::DiskComponent disk(pool, 1);
	async::WorkerService& service = disk;
	// Both lanes must be full: an idle lane would accept Run immediately instead of making it wait.
	BusyLane busy0(disk, 0);
	BusyLane busy1(disk, 1);
	FillLane(disk, 0);
	FillLane(disk, 1);

	asio::cancellation_signal sendSignal;
	asio::cancellation_signal runSignal;
	auto sendResult = std::make_shared<std::promise<bool>>();
	auto runResult = std::make_shared<std::promise<bool>>();
	std::future<bool> sendDone = sendResult->get_future();
	std::future<bool> runDone = runResult->get_future();
	std::atomic<bool> runWork{false};

	asio::io_context ctx;
	asio::steady_timer cancel(ctx, 100ms);
	cancel.async_wait(
		[&](const async::ErrorCode& ec)
		{
			if (!ec)
			{
				sendSignal.emit(asio::cancellation_type::terminal);
				runSignal.emit(asio::cancellation_type::terminal);
				// A canceled channel send completes on the lane's executor, so free the blocked lanes.
				busy0.Release();
				busy1.Release();
			}
		});
	asio::co_spawn(
		ctx,
		[&]() -> async::Awaitable<void>
		{
			const bool sent = co_await disk.Send(0, [] {});
			sendResult->set_value(sent);
		},
		asio::bind_cancellation_slot(sendSignal.slot(), asio::detached));
	asio::co_spawn(
		ctx,
		[&]() -> async::Awaitable<void>
		{
			const bool accepted = co_await service.Run([&runWork] { runWork = true; });
			runResult->set_value(accepted);
		},
		asio::bind_cancellation_slot(runSignal.slot(), asio::detached));
	ctx.run();

	BOOST_REQUIRE(sendDone.wait_for(2s) == std::future_status::ready);
	BOOST_REQUIRE(runDone.wait_for(2s) == std::future_status::ready);
	BOOST_CHECK(!sendDone.get());
	BOOST_CHECK(!runDone.get());
	BOOST_CHECK(!runWork.load());

	disk.Stop();

	// A leaked depth on one lane would make that lane always win AssignLane and stop the rotation.
	const auto checkRotation = [&]
	{
		const size_t first = disk.AssignLane();
		const size_t second = disk.AssignLane();
		const size_t third = disk.AssignLane();
		const size_t fourth = disk.AssignLane();
		BOOST_CHECK_EQUAL(second, (first + 1) % 2);
		BOOST_CHECK_EQUAL(third, first);
		BOOST_CHECK_EQUAL(fourth, second);
	};
	checkRotation();

	// Refused waits after Stop also restore depth without running their work.
	bool sendRefused = true;
	bool runRefused = true;
	bool refusedWork = false;
	asio::co_spawn(
		ctx,
		[&]() -> async::Awaitable<void>
		{
			sendRefused = co_await disk.Send(0, [] {});
			runRefused = co_await service.Run([&refusedWork] { refusedWork = true; });
		},
		asio::detached);
	ctx.restart();
	ctx.run();

	BOOST_CHECK(!sendRefused);
	BOOST_CHECK(!runRefused);
	BOOST_CHECK(!refusedWork);
	checkRotation();
}

BOOST_AUTO_TEST_CASE(DiskComponent_AcceptedRunCompletesDuringStop)
{
	async::ExecutorPool pool(1);
	disk::DiskComponent disk(pool, 1);
	async::WorkerService& service = disk;
	auto started = std::make_shared<std::promise<void>>();
	auto release = std::make_shared<std::promise<void>>();
	const std::shared_future<void> releaseGate = release->get_future().share();
	auto runDone = std::make_shared<std::promise<bool>>();
	auto stopStarted = std::make_shared<std::promise<void>>();
	auto stopDone = std::make_shared<std::promise<void>>();
	std::future<void> startedFuture = started->get_future();
	std::future<bool> runDoneFuture = runDone->get_future();
	std::future<void> stopStartedFuture = stopStarted->get_future();
	std::future<void> stopDoneFuture = stopDone->get_future();
	std::atomic<int> finished{0};

	asio::io_context ctx;
	asio::co_spawn(
		ctx,
		[&]() -> async::Awaitable<void>
		{
			const bool ok = co_await service.Run(
				[&, started, releaseGate]
				{
					started->set_value();
					releaseGate.wait();
					++finished;
				});
			runDone->set_value(ok);
		},
		asio::detached);
	std::thread runner([&ctx] { ctx.run(); });
	BOOST_REQUIRE(startedFuture.wait_for(2s) == std::future_status::ready);

	std::thread stopper(
		[&]
		{
			stopStarted->set_value();
			disk.Stop();
			stopDone->set_value();
		});
	BOOST_REQUIRE(stopStartedFuture.wait_for(2s) == std::future_status::ready);
	BOOST_CHECK(stopDoneFuture.wait_for(100ms) == std::future_status::timeout);
	BOOST_CHECK_EQUAL(finished.load(), 0);

	release->set_value();
	BOOST_REQUIRE(runDoneFuture.wait_for(2s) == std::future_status::ready);
	const bool ok = runDoneFuture.get();
	BOOST_REQUIRE(stopDoneFuture.wait_for(2s) == std::future_status::ready);
	stopper.join();
	runner.join();

	BOOST_CHECK(ok);
	BOOST_CHECK_EQUAL(finished.load(), 1);
}

BOOST_AUTO_TEST_CASE(DiskComponent_RunPreservesLaneOrder)
{
	async::ExecutorPool pool(1);
	disk::DiskComponent disk(pool, 1);
	async::WorkerService& service = disk;
	auto release = std::make_shared<std::promise<void>>();
	const std::shared_future<void> gate = release->get_future().share();
	std::mutex mutex;
	std::vector<int> order;
	std::vector<int> results;

	asio::io_context ctx;
	for (int i = 0; i < 5; ++i)
	{
		asio::co_spawn(
			ctx,
			[&, i, gate]() -> async::Awaitable<void>
			{
				const int index = i;
				const bool ok = co_await service.Run(
					[&, index, gate]
					{
						gate.wait();
						std::lock_guard<std::mutex> lock(mutex);
						order.push_back(index);
					});
				std::lock_guard<std::mutex> lock(mutex);
				results.push_back(ok ? 1 : 0);
			},
			asio::detached);
	}
	asio::steady_timer releaseTimer(ctx, 100ms);
	releaseTimer.async_wait(
		[&](const async::ErrorCode& ec)
		{
			if (!ec)
			{
				release->set_value();
			}
		});
	ctx.run();
	disk.Stop();

	BOOST_CHECK(order == std::vector<int>({0, 1, 2, 3, 4}));
	BOOST_CHECK(results == std::vector<int>({1, 1, 1, 1, 1}));
}

BOOST_AUTO_TEST_SUITE_END()
