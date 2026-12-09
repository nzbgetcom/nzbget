#include "nzbget.h"

#include <boost/test/unit_test.hpp>

#include <chrono>
#include <future>
#include <memory>
#include <thread>
#include <utility>

#include "WorkGate.h"

using namespace async;

BOOST_AUTO_TEST_SUITE(AsyncTest)

BOOST_AUTO_TEST_CASE(WorkGate_WaitIdleReturnsWithoutTickets)
{
	WorkGate gate;

	BOOST_CHECK_NO_THROW(gate.WaitIdle()); // returning at all is the check: a hang would time the test out
}

BOOST_AUTO_TEST_CASE(WorkGate_WaitIdleBlocksWhileTicketLives)
{
	WorkGate gate;
	auto ticket = std::make_unique<WorkGate::Ticket>(gate.Enter());
	std::promise<void> idle;
	std::future<void> idleFuture = idle.get_future();
	std::thread waiter(
		[&gate, &idle]
		{
			gate.WaitIdle();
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
	auto original = std::make_unique<WorkGate::Ticket>(gate.Enter());
	auto moved = std::make_unique<WorkGate::Ticket>(std::move(*original));
	original.reset();
	std::promise<void> idle;
	std::future<void> idleFuture = idle.get_future();
	std::thread waiter(
		[&gate, &idle]
		{
			gate.WaitIdle();
			idle.set_value();
		});

	BOOST_CHECK(idleFuture.wait_for(std::chrono::milliseconds{50}) == std::future_status::timeout);
	moved.reset();
	BOOST_REQUIRE(idleFuture.wait_for(std::chrono::seconds{2}) == std::future_status::ready);
	waiter.join();
}

BOOST_AUTO_TEST_SUITE_END()
