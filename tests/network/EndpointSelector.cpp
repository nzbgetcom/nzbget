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

#include "TestSupport.h"
#include "daemon/network/EndpointSelector.h"

using namespace network;
using namespace std::chrono_literals;

BOOST_AUTO_TEST_SUITE(NetworkTest)

namespace
{

struct FakeEndpoint
{
	Error error{Error::None};
	std::shared_ptr<AsyncGate> started;
	std::shared_ptr<AsyncGate> pending;
};

FakeEndpoint Succeeds(std::shared_ptr<AsyncGate> pending = nullptr)
{
	return {Error::None, nullptr, std::move(pending)};
}

FakeEndpoint Fails(Error error)
{
	return {error, nullptr, nullptr};
}

FakeEndpoint Gated(Error error, std::shared_ptr<AsyncGate> started, std::shared_ptr<AsyncGate> pending)
{
	return {error, std::move(started), std::move(pending)};
}

struct DialCall
{
	std::vector<uint16_t> ports;
	std::chrono::milliseconds delay;
};

class FakeTransport final : public Transport
{
public:
	Awaitable<Result<size_t>> Read(MutableBuffer) override { co_return Error::InvalidState; }
	Awaitable<Result<void>> Send(ConstBuffer) override { co_return Result<void>{}; }
	void SetReadCap(std::optional<std::chrono::steady_clock::time_point>) override {}
	Awaitable<Result<void>> Close() override { co_return Result<void>{}; }
	tcp::endpoint LocalEndpoint() override { return {}; }
	void Cancel() noexcept override {}
};

struct Fakes
{
	std::map<uint16_t, FakeEndpoint> behavior; // per endpoint outcome
	std::deque<FakeEndpoint> script; // consumed by the next dials, in order; overrides the endpoint outcome
	std::vector<DialCall> calls;
};

/// Simulated dial: signals @p started, waits for @p pending, then returns its error or a fake connection.
Awaitable<Result<DialedTransport>> FakeDial(Executor, Endpoints endpoints, Fakes& fakes,
	std::chrono::milliseconds delay)
{
	DialCall call{{}, delay};
	for (const auto& endpoint : endpoints)
	{
		call.ports.push_back(endpoint.port());
	}
	fakes.calls.push_back(call);

	FakeEndpoint outcome = fakes.behavior.at(endpoints.front().port());
	if (!fakes.script.empty())
	{
		outcome = fakes.script.front();
		fakes.script.pop_front();
	}
	if (outcome.started)
	{
		outcome.started->Open();
	}
	if (outcome.pending)
	{
		co_await outcome.pending->Wait();
	}
	if (outcome.error != Error::None)
	{
		co_return outcome.error;
	}
	co_return DialedTransport{std::make_shared<FakeTransport>(), endpoints.front()};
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
	std::shared_ptr<EndpointSelector> selector{
		std::make_shared<EndpointSelector>(asio::make_strand(Executor{ctx.get_executor()}), MakeDialer(fakes))};
};

struct Outcome
{
	bool ok{false};
	bool hasTransport{false};
	Error error{Error::None};
	tcp::endpoint endpoint{};
	std::shared_ptr<AsyncGate> done;
};

tcp::endpoint V4(uint16_t port)
{
	return Loopback(port);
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
	else
	{
		out.hasTransport = result.value().transport != nullptr;
		out.endpoint = result.value().endpoint;
	}
	if (out.done)
	{
		out.done->Open();
	}
}

void Spawn(Harness& h, Outcome& out, Endpoints endpoints)
{
	out.done = std::make_shared<AsyncGate>(h.ctx.get_executor());
	asio::co_spawn(h.ctx, ConnectInto(*h.selector, h.ctx.get_executor(), std::move(endpoints), out), asio::detached);
}

/// Runs a scenario as one coroutine: its steps are sequential, so the test can change the fakes between them.
void RunScenario(Harness& h, Awaitable<void> scenario)
{
	RunBlocking(h.ctx, std::move(scenario), std::chrono::seconds{10});
}

template <typename Range>
Awaitable<void> WaitAll(Range& outcomes)
{
	for (auto& out : outcomes)
	{
		if constexpr (std::is_pointer_v<std::decay_t<decltype(out)>>)
		{
			co_await out->done->Wait();
		}
		else
		{
			co_await out.done->Wait();
		}
	}
}

Awaitable<void> TwoDials(Harness& h, Outcome& first, Outcome& second)
{
	co_await ConnectInto(*h.selector, h.ctx.get_executor(), Pair(), first);
	co_await ConnectInto(*h.selector, h.ctx.get_executor(), Pair(), second);
}

Awaitable<void> FailWinnerThenReprobe(Harness& h, Outcome& first, Outcome& second)
{
	co_await ConnectInto(*h.selector, h.ctx.get_executor(), Pair(), first);
	// The known winner fails, then the reprobe records both dials before the usable one completes.
	h.fakes.script.push_back(Fails(Error::ConnectFailed));
	const auto loserStarted = std::make_shared<AsyncGate>(h.ctx.get_executor());
	h.fakes.behavior[1002] = Gated(Error::ConnectFailed, loserStarted, nullptr);
	h.fakes.behavior[1001] = Succeeds(loserStarted);
	co_await ConnectInto(*h.selector, h.ctx.get_executor(), Pair(), second);
}

Awaitable<void> WinnerFailureThenRetry(Harness& h, Error failure, Outcome& first, Outcome& second, Outcome& third)
{
	co_await ConnectInto(*h.selector, h.ctx.get_executor(), Pair(), first);
	h.fakes.behavior[1002] = Fails(failure);
	co_await ConnectInto(*h.selector, h.ctx.get_executor(), Pair(), second);
	h.fakes.behavior[1002] = Succeeds();
	co_await ConnectInto(*h.selector, h.ctx.get_executor(), Pair(), third);
}

Awaitable<void> SingleThenPair(Harness& h, Outcome& single, Outcome& pair)
{
	co_await ConnectInto(*h.selector, h.ctx.get_executor(), Endpoints{V4(1001)}, single);
	// Hold the first probe endpoint until the second one starts, so both probe calls are recorded.
	const auto secondStarted = std::make_shared<AsyncGate>(h.ctx.get_executor());
	h.fakes.behavior[1001] = Succeeds(secondStarted);
	h.fakes.behavior[1002] = Gated(Error::None, secondStarted, nullptr);
	co_await ConnectInto(*h.selector, h.ctx.get_executor(), Pair(), pair);
}

}

// The first dial dials each endpoint at once, TLS included; the fastest usable connection wins whatever its family,
// and the next dial goes straight to that winner.
BOOST_AUTO_TEST_CASE(EndpointSelector_ProbeRacesAllEndpointsAndFastestWinsWhateverTheFamily)
{
	Harness h;
	const auto slow = std::make_shared<AsyncGate>(h.ctx.get_executor());
	h.fakes.behavior = {{1001, Succeeds(slow)}, {1002, Succeeds()}};
	Outcome first;
	Outcome second;

	RunScenario(h, TwoDials(h, first, second));

	BOOST_CHECK(first.ok);
	BOOST_CHECK(second.ok);
	BOOST_CHECK(first.hasTransport);
	BOOST_CHECK(second.hasTransport);
	BOOST_CHECK(first.endpoint == V6(1002));
	BOOST_CHECK(second.endpoint == V6(1002));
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
	const auto slowTls = std::make_shared<AsyncGate>(h.ctx.get_executor());
	h.fakes.behavior = {{1001, Succeeds(slowTls)}, {1002, Succeeds()}};
	Outcome first;
	Outcome second;

	RunScenario(h, TwoDials(h, first, second));

	BOOST_REQUIRE(first.ok);
	BOOST_CHECK(second.ok);
	BOOST_REQUIRE_EQUAL(h.fakes.calls.size(), 3);
	BOOST_CHECK(h.fakes.calls[0].ports == std::vector<uint16_t>{1001});
	BOOST_CHECK(h.fakes.calls[1].ports == std::vector<uint16_t>{1002});
	BOOST_CHECK(h.fakes.calls[2].ports == std::vector<uint16_t>{1002});
}

// Sixteen dials that arrive together share one probe: the other fifteen wait and then dial the winner alone.
BOOST_AUTO_TEST_CASE(EndpointSelector_ConcurrentDialsShareOneProbe)
{
	Harness h;
	const auto slow = std::make_shared<AsyncGate>(h.ctx.get_executor());
	h.fakes.behavior = {{1001, Succeeds(slow)}, {1002, Succeeds()}};
	std::vector<Outcome> outcomes(16);
	for (auto& out : outcomes)
	{
		Spawn(h, out, Pair());
	}

	RunScenario(h, WaitAll(outcomes));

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
	h.fakes.behavior = {{1001, Fails(Error::ConnectFailed)}, {1002, Fails(Error::ConnectFailed)}};
	Outcome outs[3];

	for (auto& out : outs)
	{
		Spawn(h, out, Pair());
	}
	RunScenario(h, WaitAll(outs));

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
	h.fakes.behavior = {{1001, Succeeds()}, {1002, Succeeds()}};
	h.fakes.script = {Fails(Error::Canceled), Fails(Error::Canceled)};
	Outcome prober;
	Outcome waiter;

	Spawn(h, prober, Pair());
	Spawn(h, waiter, Pair());
	RunScenario(h, [&]() -> Awaitable<void>
	{
		Outcome* outcomes[] = {&prober, &waiter};
		co_await WaitAll(outcomes);
	}());

	BOOST_CHECK(!prober.ok);
	BOOST_CHECK(prober.error == Error::Canceled);
	BOOST_CHECK(waiter.ok);
	BOOST_REQUIRE_EQUAL(h.fakes.calls.size(), 4);
}

// A transport failure of the known winner forgets it, and that dial probes the endpoints again.
BOOST_AUTO_TEST_CASE(EndpointSelector_FailedWinnerIsForgottenAndReprobed)
{
	Harness h;
	const auto slow = std::make_shared<AsyncGate>(h.ctx.get_executor());
	h.fakes.behavior = {{1001, Succeeds(slow)}, {1002, Succeeds()}};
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

BOOST_AUTO_TEST_CASE(EndpointSelector_ProbePreservesNonAddressError)
{
	Harness h;
	h.fakes.behavior = {{1001, Fails(Error::ServerNameFailed)}, {1002, Fails(Error::ConnectFailed)}};
	Outcome out;

	RunScenario(h, ConnectInto(*h.selector, h.ctx.get_executor(), Pair(), out));

	BOOST_CHECK(!out.ok);
	BOOST_CHECK(out.error == Error::ServerNameFailed);
}

// A verification failure is not the address's fault: the winner stays known.
BOOST_AUTO_TEST_CASE(EndpointSelector_TlsVerifyFailureKeepsWinner)
{
	Harness h;
	const auto slow = std::make_shared<AsyncGate>(h.ctx.get_executor());
	h.fakes.behavior = {{1001, Succeeds(slow)}, {1002, Succeeds()}};
	Outcome first;
	Outcome second;
	Outcome third;
	RunScenario(h, WinnerFailureThenRetry(h, Error::TlsVerifyFailed, first, second, third));

	BOOST_REQUIRE(first.ok);

	BOOST_CHECK(second.error == Error::TlsVerifyFailed);
	BOOST_CHECK(third.ok);
	BOOST_REQUIRE_EQUAL(h.fakes.calls.size(), 4);
	BOOST_CHECK(h.fakes.calls[2].ports == std::vector<uint16_t>{1002});
	BOOST_CHECK(h.fakes.calls[3].ports == std::vector<uint16_t>{1002});
}

// A host-level TLS error is not the address's fault either: the winner stays known.
BOOST_AUTO_TEST_CASE(EndpointSelector_ServerNameFailureKeepsWinner)
{
	Harness h;
	const auto slow = std::make_shared<AsyncGate>(h.ctx.get_executor());
	h.fakes.behavior = {{1001, Succeeds(slow)}, {1002, Succeeds()}};
	Outcome first;
	Outcome second;
	Outcome third;
	RunScenario(h, WinnerFailureThenRetry(h, Error::ServerNameFailed, first, second, third));

	BOOST_REQUIRE(first.ok);

	BOOST_CHECK(second.error == Error::ServerNameFailed);
	BOOST_CHECK(third.ok);
	BOOST_REQUIRE_EQUAL(h.fakes.calls.size(), 4);
	BOOST_CHECK(h.fakes.calls[2].ports == std::vector<uint16_t>{1002});
	BOOST_CHECK(h.fakes.calls[3].ports == std::vector<uint16_t>{1002});
}

// With one candidate there is nothing to choose: the dial is plain and nothing is recorded.
BOOST_AUTO_TEST_CASE(EndpointSelector_OneCandidateBypassesWinnerBook)
{
	Harness h;
	h.fakes.behavior = {{1001, Succeeds()}, {1002, Succeeds()}};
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
	h.fakes.behavior = {{1001, Succeeds()}, {1002, Succeeds()}};
	const auto probeRelease = std::make_shared<AsyncGate>(h.ctx.get_executor());
	const auto firstProbeStarted = std::make_shared<AsyncGate>(h.ctx.get_executor());
	const auto secondProbeStarted = std::make_shared<AsyncGate>(h.ctx.get_executor());
	h.fakes.script = {Gated(Error::None, firstProbeStarted, probeRelease),
		Gated(Error::None, secondProbeStarted, probeRelease)};
	Outcome prober;
	Outcome waiter;

	Spawn(h, prober, Pair());
	Spawn(h, waiter, Pair());
	RunScenario(h, [&]() -> Awaitable<void>
	{
		co_await firstProbeStarted->Wait();
		co_await secondProbeStarted->Wait();
		h.selector->Close();
		co_await waiter.done->Wait();
		BOOST_CHECK(!prober.ok);
		probeRelease->Open();
		co_await prober.done->Wait();
	}());

	BOOST_CHECK(prober.ok);
	BOOST_CHECK(waiter.ok);
	// Two single-endpoint probe dials, then the staggered dial of both endpoints after Close.
	BOOST_REQUIRE_EQUAL(h.fakes.calls.size(), 3);
	BOOST_CHECK(h.fakes.calls[2].ports == (std::vector<uint16_t>{1001, 1002}));
	BOOST_CHECK(h.fakes.calls[2].delay == std::chrono::milliseconds{250});
}

// The owner may close and drop the selector with a probe in flight: the dial and the posted work keep it alive.
BOOST_AUTO_TEST_CASE(EndpointSelector_OwnerMayDropItWithADialInFlight)
{
	Harness h;
	h.fakes.behavior = {{1001, Succeeds()}, {1002, Succeeds()}};
	const auto release = std::make_shared<AsyncGate>(h.ctx.get_executor());
	const auto firstStarted = std::make_shared<AsyncGate>(h.ctx.get_executor());
	const auto secondStarted = std::make_shared<AsyncGate>(h.ctx.get_executor());
	h.fakes.script = {Gated(Error::None, firstStarted, release), Gated(Error::None, secondStarted, release)};
	const std::weak_ptr<EndpointSelector> alive = h.selector;
	Outcome out;

	Spawn(h, out, Pair());
	RunScenario(h, [&]() -> Awaitable<void>
	{
		co_await firstStarted->Wait();
		co_await secondStarted->Wait();
		h.selector->Close();
		h.selector.reset();
		BOOST_CHECK(!alive.expired());
		release->Open();
		co_await out.done->Wait();
	}());
	Drain(h.ctx);

	BOOST_CHECK(out.ok);
	BOOST_CHECK(alive.expired());
}

BOOST_AUTO_TEST_SUITE_END()
