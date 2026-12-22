#include "nzbget.h"

#include <boost/test/unit_test.hpp>

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <stdexcept>
#include <thread>
#include <utility>

#include "ExecutorPool.h"
#include "WorkGate.h"

using namespace async;

BOOST_AUTO_TEST_SUITE(AsyncTest)

BOOST_AUTO_TEST_CASE(WorkGate_CloseAndWaitReturnsWithoutTickets)
{
	WorkGate gate;

	BOOST_CHECK_NO_THROW(gate.CloseAndWait()); // returning at all is the check: a hang would time the test out
}

BOOST_AUTO_TEST_CASE(WorkGate_EnterRefusedAfterClose)
{
	WorkGate gate;
	gate.CloseAndWait();

	BOOST_CHECK(!gate.Enter());
}

BOOST_AUTO_TEST_CASE(WorkGate_PostCountedRunsBeforeCloseReturns)
{
	ExecutorPool pool{1};
	WorkGate gate;
	std::atomic<bool> ran{false};
	PostCounted(gate, pool.Next(),
		[&ran]
		{
			std::this_thread::sleep_for(std::chrono::milliseconds{50});
			ran = true;
		});

	gate.CloseAndWait();

	BOOST_CHECK(ran);
}

BOOST_AUTO_TEST_CASE(WorkGate_PostCountedSkipsClosedGate)
{
	ExecutorPool pool{1};
	WorkGate gate;
	gate.CloseAndWait();
	std::atomic<bool> ran{false};
	PostCounted(gate, pool.Next(), [&ran] { ran = true; });
	// One thread runs handlers in post order: the marker runs after anything PostCounted would have queued.
	std::promise<void> marker;
	std::future<void> markerRan = marker.get_future();
	asio::post(pool.Next(), [&marker] { marker.set_value(); });

	BOOST_REQUIRE(markerRan.wait_for(std::chrono::seconds{2}) == std::future_status::ready);
	BOOST_CHECK(!ran);
}

// A throwing handler still releases its ticket, so CloseAndWait does not hang, and the shard keeps running.
BOOST_AUTO_TEST_CASE(WorkGate_PostCountedHandlerThrowStillReleasesTicket)
{
	ExecutorPool pool{1};
	WorkGate gate;
	PostCounted(gate, pool.Next(), [] { throw std::runtime_error("boom"); });

	BOOST_CHECK_NO_THROW(gate.CloseAndWait());
	std::promise<void> marker;
	std::future<void> markerRan = marker.get_future();
	asio::post(pool.Next(), [&marker] { marker.set_value(); });
	BOOST_REQUIRE(markerRan.wait_for(std::chrono::seconds{2}) == std::future_status::ready);
}

BOOST_AUTO_TEST_CASE(WorkGate_CloseAndWaitBlocksWhileTicketLives)
{
	WorkGate gate;
	auto ticket = std::make_unique<WorkGate::Ticket>(gate.Enter().value());
	std::promise<void> idle;
	std::future<void> idleFuture = idle.get_future();
	std::thread waiter(
		[&gate, &idle]
		{
			gate.CloseAndWait();
			idle.set_value();
		});

	BOOST_CHECK(idleFuture.wait_for(std::chrono::milliseconds{50}) == std::future_status::timeout);
	ticket.reset();
	BOOST_REQUIRE(idleFuture.wait_for(std::chrono::seconds{2}) == std::future_status::ready);
	waiter.join();
}

BOOST_AUTO_TEST_CASE(WorkGate_MovedTicketCountsOnce)
{
	WorkGate gate;
	auto original = std::make_unique<WorkGate::Ticket>(gate.Enter().value());
	auto moved = std::make_unique<WorkGate::Ticket>(std::move(*original));
	original.reset();
	std::promise<void> idle;
	std::future<void> idleFuture = idle.get_future();
	std::thread waiter(
		[&gate, &idle]
		{
			gate.CloseAndWait();
			idle.set_value();
		});

	BOOST_CHECK(idleFuture.wait_for(std::chrono::milliseconds{50}) == std::future_status::timeout);
	moved.reset();
	BOOST_REQUIRE(idleFuture.wait_for(std::chrono::seconds{2}) == std::future_status::ready);
	waiter.join();
}

BOOST_AUTO_TEST_SUITE_END()
