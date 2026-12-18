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

#include <algorithm>
#include <deque>
#include <map>

#include "daemon/network/EndpointSelector.h"

using namespace network;
using namespace std::chrono_literals;

BOOST_AUTO_TEST_SUITE(NetworkTest)

namespace
{

using Clock = std::chrono::steady_clock;

struct FakeEndpoint
{
	std::chrono::milliseconds latency{0};
	Error error{Error::None};
};

struct DialCall
{
	std::vector<uint16_t> ports;
	std::chrono::milliseconds delay;
};

struct Fakes
{
	std::map<uint16_t, FakeEndpoint> behavior; // per endpoint: the fastest one wins, as the race would decide
	std::deque<FakeEndpoint> script; // consumed by the next dials, in order; overrides the outcome of the winner
	std::vector<DialCall> calls;
};

/// Simulated dial: the fastest endpoint by its behavior wins, after its latency. Connections are not sockets.
Awaitable<Result<EndpointSelector::Dialed>> FakeDial(Executor executor, Endpoints endpoints, Fakes& fakes,
	std::chrono::milliseconds delay)
{
	DialCall call{{}, delay};
	for (const auto& endpoint : endpoints)
	{
		call.ports.push_back(endpoint.port());
	}
	fakes.calls.push_back(call);

	const auto winner = *std::min_element(endpoints.begin(), endpoints.end(),
		[&fakes](const tcp::endpoint& a, const tcp::endpoint& b)
		{ return fakes.behavior.at(a.port()).latency < fakes.behavior.at(b.port()).latency; });
	FakeEndpoint outcome = fakes.behavior.at(winner.port());
	if (!fakes.script.empty())
	{
		outcome = fakes.script.front();
		fakes.script.pop_front();
	}

	SteadyTimer timer(executor);
	timer.expires_after(outcome.latency);
	co_await timer.async_wait(asio::as_tuple(asio::use_awaitable));
	if (outcome.error != Error::None)
	{
		co_return outcome.error;
	}
	co_return EndpointSelector::Dialed{std::make_shared<Connection>(executor, Options{}, nullptr), winner};
}

EndpointSelector::Dialer MakeDialer(Fakes& fakes)
{
	return [&fakes](Executor executor, Endpoints endpoints, Options, std::shared_ptr<ssl::context>,
			std::chrono::milliseconds delay)
	{ return FakeDial(executor, std::move(endpoints), fakes, delay); };
}

struct Harness
{
	asio::io_context ctx;
	Fakes fakes;
	EndpointSelector selector{asio::make_strand(Executor{ctx.get_executor()}), MakeDialer(fakes)};
};

struct Outcome
{
	bool ok{false};
	Error error{Error::None};
	Clock::time_point finished{};
};

tcp::endpoint V4(uint16_t port)
{
	return tcp::endpoint(asio::ip::make_address("127.0.0.1"), port);
}

tcp::endpoint V6(uint16_t port)
{
	return tcp::endpoint(asio::ip::make_address("::1"), port);
}

Endpoints Pair()
{
	return {V4(1001), V6(1002)};
}

Options Target()
{
	Options options;
	options.host = "news.example";
	return options;
}

Awaitable<void> ConnectInto(EndpointSelector& selector, Executor executor, Endpoints endpoints, Outcome& out)
{
	auto result = co_await selector.Connect(executor, 119, std::move(endpoints), Target(), nullptr);
	out.ok = result.has_value();
	if (!result.has_value())
	{
		out.error = result.error();
	}
	out.finished = Clock::now();
}

Awaitable<void> CloseAfter(Executor executor, EndpointSelector& selector, std::chrono::milliseconds delay)
{
	SteadyTimer timer(executor);
	timer.expires_after(delay);
	co_await timer.async_wait(asio::as_tuple(asio::use_awaitable));
	selector.Close();
}

void Spawn(Harness& h, Outcome& out, Endpoints endpoints)
{
	asio::co_spawn(h.ctx, ConnectInto(h.selector, h.ctx.get_executor(), std::move(endpoints), out), asio::detached);
}

/// Runs a scenario as one coroutine: its steps are sequential, so the test can change the fakes between them.
void RunScenario(Harness& h, Awaitable<void> scenario)
{
	asio::co_spawn(h.ctx, std::move(scenario), asio::detached);
	h.ctx.run();
}

Awaitable<void> TwoDials(Harness& h, Outcome& first, Outcome& second)
{
	co_await ConnectInto(h.selector, h.ctx.get_executor(), Pair(), first);
	co_await ConnectInto(h.selector, h.ctx.get_executor(), Pair(), second);
}

Awaitable<void> FailWinnerThenReprobe(Harness& h, Outcome& first, Outcome& second)
{
	co_await ConnectInto(h.selector, h.ctx.get_executor(), Pair(), first);
	h.fakes.behavior[1002] = {50ms, Error::ConnectFailed};
	h.fakes.behavior[1001] = {0ms, Error::None};
	co_await ConnectInto(h.selector, h.ctx.get_executor(), Pair(), second);
}

Awaitable<void> TlsFailureThenRetry(Harness& h, Outcome& first, Outcome& second, Outcome& third)
{
	co_await ConnectInto(h.selector, h.ctx.get_executor(), Pair(), first);
	h.fakes.behavior[1002] = {0ms, Error::TlsVerifyFailed};
	co_await ConnectInto(h.selector, h.ctx.get_executor(), Pair(), second);
	h.fakes.behavior[1002] = {0ms, Error::None};
	co_await ConnectInto(h.selector, h.ctx.get_executor(), Pair(), third);
}

Awaitable<void> SingleThenPair(Harness& h, Outcome& single, Outcome& pair)
{
	co_await ConnectInto(h.selector, h.ctx.get_executor(), Endpoints{V4(1001)}, single);
	co_await ConnectInto(h.selector, h.ctx.get_executor(), Pair(), pair);
}

}

// The first dial dials each endpoint at once, TLS included; the fastest usable connection wins whatever its family,
// and the next dial goes straight to that winner.
BOOST_AUTO_TEST_CASE(EndpointSelector_ProbeRacesAllEndpointsAndFastestWinsWhateverTheFamily)
{
	Harness h;
	h.fakes.behavior = {{1001, {50ms, Error::None}}, {1002, {0ms, Error::None}}};
	Outcome first;
	Outcome second;

	RunScenario(h, TwoDials(h, first, second));

	BOOST_CHECK(first.ok);
	BOOST_CHECK(second.ok);
	BOOST_REQUIRE_EQUAL(h.fakes.calls.size(), 3);
	BOOST_CHECK(h.fakes.calls[0].ports == std::vector<uint16_t>{1001});
	BOOST_CHECK(h.fakes.calls[1].ports == std::vector<uint16_t>{1002});
	BOOST_CHECK(h.fakes.calls[0].delay == 0ms);
	BOOST_CHECK(h.fakes.calls[1].delay == 0ms);
	BOOST_CHECK(h.fakes.calls[2].ports == std::vector<uint16_t>{1002});
}

// A quick TCP endpoint that stalls or fails TLS must not delay choosing another endpoint that finishes TLS sooner.
BOOST_AUTO_TEST_CASE(EndpointSelector_ProbeIgnoresSlowTlsWhenAnotherEndpointIsUsable)
{
	Harness h;
	h.fakes.behavior = {{1001, {500ms, Error::TlsHandshakeFailed}}, {1002, {20ms, Error::None}}};
	Outcome first;
	Outcome second;
	const auto started = Clock::now();

	RunScenario(h, TwoDials(h, first, second));

	BOOST_REQUIRE(first.ok);
	BOOST_CHECK(second.ok);
	BOOST_CHECK_LT(first.finished - started, 400ms);
	BOOST_REQUIRE_EQUAL(h.fakes.calls.size(), 3);
	BOOST_CHECK(h.fakes.calls[0].ports == std::vector<uint16_t>{1001});
	BOOST_CHECK(h.fakes.calls[1].ports == std::vector<uint16_t>{1002});
	BOOST_CHECK(h.fakes.calls[2].ports == std::vector<uint16_t>{1002});
}

// Sixteen dials that arrive together share one probe: the other fifteen wait and then dial the winner alone.
BOOST_AUTO_TEST_CASE(EndpointSelector_ConcurrentDialsShareOneProbe)
{
	Harness h;
	h.fakes.behavior = {{1001, {50ms, Error::None}}, {1002, {20ms, Error::None}}};
	std::vector<Outcome> outcomes(16);
	for (auto& out : outcomes)
	{
		Spawn(h, out, Pair());
	}

	h.ctx.run();

	BOOST_REQUIRE_EQUAL(h.fakes.calls.size(), 17);
	const auto probeCalls1001 = std::count_if(h.fakes.calls.begin(), h.fakes.calls.end(),
		[](const DialCall& call) { return call.ports == std::vector<uint16_t>{1001}; });
	const auto winnerCalls1002 = std::count_if(h.fakes.calls.begin(), h.fakes.calls.end(),
		[](const DialCall& call) { return call.ports == std::vector<uint16_t>{1002}; });
	BOOST_CHECK_EQUAL(probeCalls1001, 1);
	BOOST_CHECK_EQUAL(winnerCalls1002, 16);
	BOOST_CHECK(std::all_of(outcomes.begin(), outcomes.end(), [](const Outcome& out) { return out.ok; }));
}

// A failed probe is one failure for everyone waiting on it: the waiters get the same error and do not dial again.
BOOST_AUTO_TEST_CASE(EndpointSelector_ProbeFailureIsSharedWithWaiters)
{
	Harness h;
	h.fakes.behavior = {{1001, {10ms, Error::ConnectFailed}}, {1002, {10ms, Error::ConnectFailed}}};
	Outcome outs[3];

	for (auto& out : outs)
	{
		Spawn(h, out, Pair());
	}
	h.ctx.run();

	BOOST_CHECK_EQUAL(h.fakes.calls.size(), 2);
	for (const auto& out : outs)
	{
		BOOST_CHECK(!out.ok);
		BOOST_CHECK(out.error == Error::ConnectFailed);
	}
}

// A cancelled probe does not fail its waiters: one of them takes over and probes again.
BOOST_AUTO_TEST_CASE(EndpointSelector_CancelledProbeHandsOverToWaiter)
{
	Harness h;
	h.fakes.behavior = {{1001, {10ms, Error::None}}, {1002, {10ms, Error::None}}};
	h.fakes.script = {{10ms, Error::Canceled}, {10ms, Error::Canceled}};
	Outcome prober;
	Outcome waiter;

	Spawn(h, prober, Pair());
	Spawn(h, waiter, Pair());
	h.ctx.run();

	BOOST_CHECK(!prober.ok);
	BOOST_CHECK(prober.error == Error::Canceled);
	BOOST_CHECK(waiter.ok);
	BOOST_REQUIRE_EQUAL(h.fakes.calls.size(), 4);
}

// A transport failure of the known winner forgets it, and that dial probes the endpoints again.
BOOST_AUTO_TEST_CASE(EndpointSelector_FailedWinnerIsForgottenAndReprobed)
{
	Harness h;
	h.fakes.behavior = {{1001, {50ms, Error::None}}, {1002, {0ms, Error::None}}};
	Outcome first;
	Outcome second;
	RunScenario(h, FailWinnerThenReprobe(h, first, second));

	BOOST_REQUIRE(first.ok);

	BOOST_CHECK(second.ok);
	BOOST_REQUIRE_EQUAL(h.fakes.calls.size(), 5);
	BOOST_CHECK(h.fakes.calls[2].ports == std::vector<uint16_t>{1002});
	std::vector<uint16_t> reprobed;
	for (size_t i = 3; i < h.fakes.calls.size(); ++i)
	{
		BOOST_REQUIRE_EQUAL(h.fakes.calls[i].ports.size(), 1);
		reprobed.push_back(h.fakes.calls[i].ports[0]);
	}
	std::sort(reprobed.begin(), reprobed.end());
	BOOST_CHECK(reprobed == (std::vector<uint16_t>{1001, 1002}));
}

// A verification failure is not the address's fault: the winner stays known.
BOOST_AUTO_TEST_CASE(EndpointSelector_TlsVerifyFailureKeepsWinner)
{
	Harness h;
	h.fakes.behavior = {{1001, {50ms, Error::None}}, {1002, {0ms, Error::None}}};
	Outcome first;
	Outcome second;
	Outcome third;
	RunScenario(h, TlsFailureThenRetry(h, first, second, third));

	BOOST_REQUIRE(first.ok);

	BOOST_CHECK(second.error == Error::TlsVerifyFailed);
	BOOST_CHECK(third.ok);
	BOOST_REQUIRE_EQUAL(h.fakes.calls.size(), 4);
	BOOST_CHECK(h.fakes.calls[2].ports == std::vector<uint16_t>{1002});
	BOOST_CHECK(h.fakes.calls[3].ports == std::vector<uint16_t>{1002});
}

// With one candidate there is nothing to choose: the dial is plain and nothing is recorded.
BOOST_AUTO_TEST_CASE(EndpointSelector_OneCandidateBypassesWinnerBook)
{
	Harness h;
	h.fakes.behavior = {{1001, {0ms, Error::None}}, {1002, {0ms, Error::None}}};
	Outcome single;
	Outcome pair;
	RunScenario(h, SingleThenPair(h, single, pair));

	BOOST_CHECK(single.ok);
	BOOST_REQUIRE_EQUAL(h.fakes.calls.size(), 3);
	BOOST_CHECK(h.fakes.calls[0].ports == std::vector<uint16_t>{1001});
	std::vector<uint16_t> probed;
	for (size_t i = 1; i < h.fakes.calls.size(); ++i)
	{
		BOOST_REQUIRE_EQUAL(h.fakes.calls[i].ports.size(), 1);
		probed.push_back(h.fakes.calls[i].ports[0]);
	}
	std::sort(probed.begin(), probed.end());
	BOOST_CHECK(probed == (std::vector<uint16_t>{1001, 1002}));
}

// Close wakes a waiter at once, and later dials use the staggered race instead of the book.
BOOST_AUTO_TEST_CASE(EndpointSelector_CloseWakesWaitersAndLaterDialsStagger)
{
	Harness h;
	h.fakes.behavior = {{1001, {0ms, Error::None}}, {1002, {0ms, Error::None}}};
	h.fakes.script = {{2000ms, Error::None}, {2000ms, Error::None}};
	Outcome prober;
	Outcome waiter;

	const auto started = Clock::now();
	Spawn(h, prober, Pair());
	Spawn(h, waiter, Pair());
	asio::co_spawn(h.ctx, CloseAfter(h.ctx.get_executor(), h.selector, 100ms), asio::detached);
	h.ctx.run();

	BOOST_CHECK(prober.ok);
	BOOST_CHECK(waiter.ok);
	BOOST_CHECK_LT(waiter.finished - started, 1000ms);
	BOOST_CHECK_GE(prober.finished - started, 1900ms);
	// Two single-endpoint probe dials, then the staggered dial of both endpoints after Close.
	BOOST_REQUIRE_EQUAL(h.fakes.calls.size(), 3);
	BOOST_CHECK(h.fakes.calls[2].ports == (std::vector<uint16_t>{1001, 1002}));
	BOOST_CHECK(h.fakes.calls[2].delay == std::chrono::milliseconds{250});
}

BOOST_AUTO_TEST_SUITE_END()
