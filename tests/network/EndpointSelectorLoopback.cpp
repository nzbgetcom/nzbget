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

#include <vector>

#include "daemon/network/EndpointSelector.h"

using namespace network;
using namespace std::chrono_literals;

BOOST_AUTO_TEST_SUITE(NetworkTest)

namespace
{

using Clock = std::chrono::steady_clock;

constexpr uint16_t SERVER_PORT = 119; // only the selector's key; every dial uses the endpoints given

Options LoopbackOptions()
{
	Options options;
	options.host = "127.0.0.1";
	// Windows retries a refused loopback SYN for ~2 s before reporting it; keep headroom.
	options.connectTimeout = 5s;
	return options;
}

/// Accepts and drops every connection, counting them. Ends when its acceptor closes.
Awaitable<void> AcceptAll(tcp::acceptor& acceptor, int& accepted)
{
	for (;;)
	{
		auto [ec, socket] = co_await acceptor.async_accept(asio::as_tuple(asio::use_awaitable));
		if (ec)
		{
			co_return;
		}
		++accepted;
	}
}

Awaitable<void> Pause(Executor executor, std::chrono::milliseconds delay)
{
	SteadyTimer timer(executor);
	timer.expires_after(delay);
	co_await timer.async_wait(asio::as_tuple(asio::use_awaitable));
}

tcp::endpoint RefusedEndpoint(asio::io_context& ctx)
{
	tcp::acceptor acceptor(ctx, tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0));
	auto endpoint = acceptor.local_endpoint();
	acceptor.close();
	return endpoint;
}

/// The rig owns the io_context, two live listeners and one port nothing listens on.
struct Rig
{
	asio::io_context ctx;
	tcp::acceptor first{ctx, tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0)};
	tcp::acceptor second{ctx, tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0)};
	tcp::endpoint refused{RefusedEndpoint(ctx)};
	int firstAccepted{0};
	int secondAccepted{0};
	EndpointSelector selector{asio::make_strand(Executor{ctx.get_executor()})};
};

struct Report
{
	bool firstOk{false};
	Clock::duration firstElapsed{};
	bool allSessionsOk{false};
	bool sameWinner{false};
	int winnerAccepts{0};
	int loserAccepts{0};
	bool afterCloseOk{false};
	tcp::endpoint winner;
	tcp::endpoint afterClose;
};

/// The whole scenario in one coroutine, so the accept loops keep running between the steps.
Awaitable<void> Run(Rig& rig, Report& report)
{
	const auto executor = rig.ctx.get_executor();
	asio::co_spawn(executor, AcceptAll(rig.first, rig.firstAccepted), asio::detached);
	asio::co_spawn(executor, AcceptAll(rig.second, rig.secondAccepted), asio::detached);
	const Endpoints candidates{rig.refused, rig.first.local_endpoint(), rig.second.local_endpoint()};

	const auto started = Clock::now();
	auto first = co_await rig.selector.Connect(executor, SERVER_PORT, candidates, LoopbackOptions(), nullptr);
	report.firstElapsed = Clock::now() - started;
	report.firstOk = first.has_value();
	if (!first.has_value())
	{
		co_return;
	}
	report.winner = first.value()->Endpoint();
	std::vector<std::shared_ptr<Connection>> held{first.value()};

	report.allSessionsOk = true;
	report.sameWinner = true;
	for (int session = 1; session < 16; ++session)
	{
		auto next = co_await rig.selector.Connect(executor, SERVER_PORT, candidates, LoopbackOptions(), nullptr);
		report.allSessionsOk = report.allSessionsOk && next.has_value();
		if (!next.has_value())
		{
			co_return;
		}
		report.sameWinner = report.sameWinner && next.value()->Endpoint() == report.winner;
		held.push_back(next.value());
	}

	// The accept loops count what reached each listener; give them a moment to run.
	co_await Pause(executor, 100ms);
	const bool firstIsWinner = report.winner.port() == rig.first.local_endpoint().port();
	report.winnerAccepts = firstIsWinner ? rig.firstAccepted : rig.secondAccepted;
	report.loserAccepts = firstIsWinner ? rig.secondAccepted : rig.firstAccepted;

	// A winner that stops listening is refused: the next session forgets it and re-probes onto the other listener.
	(firstIsWinner ? rig.first : rig.second).close();
	auto after = co_await rig.selector.Connect(executor, SERVER_PORT, candidates, LoopbackOptions(), nullptr);
	report.afterCloseOk = after.has_value();
	if (after.has_value())
	{
		report.afterClose = after.value()->Endpoint();
		held.push_back(after.value());
	}
}

/// Stops the context once the scenario ends on any path, since the accept loops would keep run() busy.
Awaitable<void> Scenario(Rig& rig, Report& report)
{
	co_await Run(rig, report);
	rig.ctx.stop();
}

}

// On loopback with one refused and two live addresses: the first session does not wait out the 250 ms stagger, the
// fifteen after it reach the same winner, the losing listener sees at most the probe's connection, and once the winner
// stops listening the next session moves to the other listener. Windows reports a refused loopback connect only after
// ~2 s, so the timing assert is not meaningful there.
#ifndef _WIN32
BOOST_AUTO_TEST_CASE(EndpointSelectorLoopback_ProbeWinsWithoutStaggerAndSessionsReuseWinner)
{
	Rig rig;
	Report report;
	asio::co_spawn(rig.ctx, Scenario(rig, report), asio::detached);
	rig.ctx.run();

	BOOST_REQUIRE(report.firstOk);
	BOOST_CHECK_LT(report.firstElapsed, 200ms);
	BOOST_CHECK(report.allSessionsOk);
	BOOST_CHECK(report.sameWinner);
	BOOST_CHECK_EQUAL(report.winnerAccepts, 16);
	BOOST_CHECK_LE(report.loserAccepts, 1);
	BOOST_CHECK(report.afterCloseOk);
	BOOST_CHECK(report.afterClose.port() != report.winner.port());
}
#endif

BOOST_AUTO_TEST_SUITE_END()
