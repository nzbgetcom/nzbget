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

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/bind_cancellation_slot.hpp>
#include <boost/asio/cancellation_signal.hpp>
#include <boost/asio/cancellation_type.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_future.hpp>

#include <functional>
#include <future>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include "TestSupport.h"
#include "daemon/network/TcpTransport.h"

using namespace network;
using namespace std::chrono_literals;

BOOST_AUTO_TEST_SUITE(NetworkTest)

namespace
{

/// Closes a disconnected transport, then gets cancelled: the next await must still throw.
Awaitable<bool> CloseThenAwaitAfterCancel(TcpTransport& transport, asio::cancellation_signal& signal)
{
	co_await transport.Close();

	SteadyTimer timer(co_await asio::this_coro::executor, std::chrono::steady_clock::time_point::max());
	// Emit after the wait is armed: a cancellation signal does not remember past emissions.
	asio::post(timer.get_executor(), [&signal] { signal.emit(asio::cancellation_type::terminal); });
	try
	{
		co_await timer.async_wait(asio::bind_cancellation_slot(signal.slot(), asio::use_awaitable));
		co_return false;
	}
	catch (const boost::system::system_error& e)
	{
		co_return e.code() == asio::error::operation_aborted;
	}
}

}

BOOST_AUTO_TEST_CASE(TcpTransport_Send_WhenNotConnected_ReturnsInvalidState)
{
	asio::io_context ctx;
	Options options = TestOptions();
	auto conn = std::make_shared<TcpTransport>(ctx.get_executor(), options);

	const char message[] = "x";
	auto result = RunBlocking(ctx, conn->Send(ConstBuffer(message, 1)));

	BOOST_CHECK(!result);
	BOOST_CHECK(result.error() == Error::InvalidState);
}

BOOST_AUTO_TEST_CASE(TcpTransport_Read_WhenNotConnected_ReturnsInvalidState)
{
	asio::io_context ctx;
	Options options = TestOptions();
	auto conn = std::make_shared<TcpTransport>(ctx.get_executor(), options);

	char buf[1];
	auto result = RunBlocking(ctx, conn->Read(MutableBuffer(buf, sizeof(buf))));

	BOOST_CHECK(!result);
	BOOST_CHECK(result.error() == Error::InvalidState);
}

BOOST_AUTO_TEST_CASE(TcpTransport_CloseKeepsCancellationForCaller)
{
	asio::io_context ctx;
	auto conn = std::make_shared<TcpTransport>(ctx.get_executor(), TestOptions());
	asio::cancellation_signal signal;

	auto fut = asio::co_spawn(ctx, CloseThenAwaitAfterCancel(*conn, signal), asio::use_future);
	ctx.run();

	BOOST_CHECK(fut.get());
}

// Cancel() on a non-owned object only sets the flag and must not throw; later operations still return Canceled.
BOOST_AUTO_TEST_CASE(TcpTransport_CancelWithoutSharedOwnerDoesNotTerminate)
{
	asio::io_context ctx;
	TcpTransport conn(ctx.get_executor(), TestOptions());
	conn.Cancel();

	auto connected = RunBlocking(ctx, conn.Connect(Loopback(9)));

	BOOST_REQUIRE(!connected);
	BOOST_CHECK(connected.error() == Error::Canceled);
}

BOOST_AUTO_TEST_SUITE_END()
