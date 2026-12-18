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
#include <boost/asio/use_future.hpp>

#include <functional>
#include <thread>
#include <vector>

#include "daemon/network/Connection.h"

using namespace network;
using namespace std::chrono_literals;

BOOST_AUTO_TEST_SUITE(NetworkTest)

namespace
{

template <typename Awaitable>
auto RunBlocking(asio::io_context& ctx, Awaitable&& awaitable)
{
	ctx.restart(); // ctx stays stopped after an earlier RunBlocking on the same context.
	auto fut = asio::co_spawn(ctx, std::forward<Awaitable>(awaitable), asio::use_future);
	std::thread stopper{[&ctx, &fut] { fut.wait(); ctx.stop(); }};
	ctx.run();
	stopper.join();
	return fut.get();
}

Options TestOptions()
{
	Options options;
	// Windows retries a refused loopback SYN for ~2 s before reporting it; keep headroom.
	options.connectTimeout = 5s;
	options.readTimeout = 2s;
	options.writeTimeout = 2s;
	return options;
}

/// Accepts one connection, echoes back whatever it reads once.
Awaitable<void> EchoOnce(tcp::acceptor& acceptor)
{
	auto socket = co_await acceptor.async_accept(asio::use_awaitable);
	char buf[64];
	size_t n = co_await socket.async_read_some(asio::buffer(buf), asio::use_awaitable);
	co_await asio::async_write(socket, asio::buffer(buf, n), asio::use_awaitable);
}

/// Cancels `connection` after `delay`, from the connection's own executor.
Awaitable<void> CancelAfter(Connection& connection, std::chrono::milliseconds delay)
{
	asio::steady_timer timer(co_await asio::this_coro::executor);
	timer.expires_after(delay);
	co_await timer.async_wait(asio::use_awaitable);
	connection.Cancel();
}

/// Closes a disconnected connection, then gets cancelled: the next await must still throw.
Awaitable<bool> CloseThenAwaitAfterCancel(Connection& connection, asio::cancellation_signal& signal)
{
	co_await connection.Close();

	asio::steady_timer timer(co_await asio::this_coro::executor);
	timer.expires_after(1s);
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

/// Accepts one connection and drops it without a word.
Awaitable<void> AcceptOnly(tcp::acceptor& acceptor)
{
	auto socket = co_await acceptor.async_accept(asio::use_awaitable);
}

/// Accepts one connection, writes one byte every `interval` for `count` rounds, then holds the socket open.
Awaitable<void> Trickle(tcp::acceptor& acceptor, std::chrono::milliseconds interval, int count)
{
	auto socket = co_await acceptor.async_accept(asio::use_awaitable);
	asio::steady_timer timer(co_await asio::this_coro::executor);
	for (int i = 0; i < count; ++i)
	{
		timer.expires_after(interval);
		co_await timer.async_wait(asio::use_awaitable);
		co_await asio::async_write(socket, asio::buffer("x", 1), asio::as_tuple(asio::use_awaitable));
	}
	timer.expires_after(10s);
	co_await timer.async_wait(asio::as_tuple(asio::use_awaitable));
}

/// Runs `action` on the connection's executor after `delay`: a read in progress is moved from another coroutine.
Awaitable<void> ActAfter(std::chrono::milliseconds delay, std::function<void()> action)
{
	asio::steady_timer timer(co_await asio::this_coro::executor);
	timer.expires_after(delay);
	co_await timer.async_wait(asio::use_awaitable);
	action();
}

/// Accepts one connection and keeps it open without reading, so the sender's writes stall.
Awaitable<void> AcceptAndHold(tcp::acceptor& acceptor)
{
	auto socket = co_await acceptor.async_accept(asio::use_awaitable);
	asio::steady_timer timer(co_await asio::this_coro::executor);
	timer.expires_after(10s);
	co_await timer.async_wait(asio::as_tuple(asio::use_awaitable));
}

/// Accepts one connection, writes a short tail and closes.
Awaitable<void> WriteThenClose(tcp::acceptor& acceptor)
{
	auto socket = co_await acceptor.async_accept(asio::use_awaitable);
	co_await asio::async_write(socket, asio::buffer("tail", 4), asio::use_awaitable);
	socket.close();
}

/// Accepts one connection and reads exactly `total` bytes back to it.
Awaitable<void> EchoExactly(tcp::acceptor& acceptor, size_t total)
{
	auto socket = co_await acceptor.async_accept(asio::use_awaitable);
	std::string data(total, '\0');
	size_t got = 0;
	while (got < total)
	{
		got += co_await socket.async_read_some(
			asio::buffer(data.data() + got, total - got), asio::use_awaitable);
	}
	co_await asio::async_write(socket, asio::buffer(data), asio::use_awaitable);
}

}

BOOST_AUTO_TEST_CASE(Connection_ConnectSendReadClose_RoundTrip)
{
	asio::io_context ctx;
	tcp::acceptor acceptor(ctx, tcp::endpoint(tcp::v4(), 0));
	const auto port = acceptor.local_endpoint().port();
	asio::co_spawn(ctx, EchoOnce(acceptor), asio::detached);

	Options options = TestOptions();
	auto conn = std::make_shared<Connection>(ctx.get_executor(), options, nullptr);

	auto result = RunBlocking(ctx, [&]() -> Awaitable<Result<void>> {
		auto connectResult = co_await conn->Connect(
			tcp::endpoint(asio::ip::make_address("127.0.0.1"), port));
		if (!connectResult) co_return connectResult;

		BOOST_CHECK(conn->IsConnected());

		const char message[] = "ping";
		auto sendResult = co_await conn->Send(ConstBuffer(message, sizeof(message) - 1));
		if (!sendResult) co_return sendResult;

		char reply[64] = {};
		auto readResult = co_await conn->Read(MutableBuffer(reply, sizeof(reply)));
		if (!readResult) co_return readResult.error();

		BOOST_CHECK_EQUAL(std::string(reply, readResult.value()), "ping");

		co_return co_await conn->Close();
	}());

	BOOST_REQUIRE(result);
	BOOST_CHECK(!conn->IsConnected());
}

BOOST_AUTO_TEST_CASE(Connection_Send_WhenNotConnected_ReturnsInvalidState)
{
	asio::io_context ctx;
	Options options = TestOptions();
	auto conn = std::make_shared<Connection>(ctx.get_executor(), options, nullptr);

	const char message[] = "x";
	auto result = RunBlocking(ctx, conn->Send(ConstBuffer(message, 1)));

	BOOST_CHECK(!result);
	BOOST_CHECK(result.error() == Error::InvalidState);
}

BOOST_AUTO_TEST_CASE(Connection_Read_WhenNotConnected_ReturnsInvalidState)
{
	asio::io_context ctx;
	Options options = TestOptions();
	auto conn = std::make_shared<Connection>(ctx.get_executor(), options, nullptr);

	char buf[1];
	auto result = RunBlocking(ctx, conn->Read(MutableBuffer(buf, sizeof(buf))));

	BOOST_CHECK(!result);
	BOOST_CHECK(result.error() == Error::InvalidState);
}

BOOST_AUTO_TEST_CASE(Connection_Connect_Timeout_ReturnsTimeout)
{
	asio::io_context ctx;
	tcp::acceptor acceptor(ctx, tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0));
	Options options = TestOptions();
	options.connectTimeout = 100ms;
	auto tls = std::make_shared<ssl::context>(ssl::context::tls_client);
	auto conn = std::make_shared<Connection>(ctx.get_executor(), options, tls);

	// TCP connects locally, but the unanswered TLS handshake times out.
	auto result = RunBlocking(ctx, conn->Connect(acceptor.local_endpoint()));

	BOOST_CHECK(!result);
	BOOST_CHECK(result.error() == Error::Timeout);
	BOOST_CHECK(!conn->IsConnected());
}

BOOST_AUTO_TEST_CASE(Connection_Cancel_ForceClosesAndResetsState)
{
	asio::io_context ctx;
	tcp::acceptor acceptor(ctx, tcp::endpoint(tcp::v4(), 0));
	const auto port = acceptor.local_endpoint().port();
	asio::co_spawn(ctx, AcceptOnly(acceptor), asio::detached);

	Options options = TestOptions();
	auto conn = std::make_shared<Connection>(ctx.get_executor(), options, nullptr);

	auto result = RunBlocking(ctx, conn->Connect(
		tcp::endpoint(asio::ip::make_address("127.0.0.1"), port)));
	BOOST_REQUIRE(result);
	BOOST_CHECK(conn->IsConnected());

	conn->Cancel();
	ctx.restart();
	ctx.run();

	BOOST_CHECK(!conn->IsConnected());
}

BOOST_AUTO_TEST_CASE(Connection_Send_StalledPeerReturnsTimeout)
{
	asio::io_context ctx;
	tcp::acceptor acceptor(ctx, tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0));
	const auto port = acceptor.local_endpoint().port();
	asio::co_spawn(ctx, AcceptAndHold(acceptor), asio::detached);

	Options options = TestOptions();
	options.writeTimeout = 200ms;
	auto conn = std::make_shared<Connection>(ctx.get_executor(), options, nullptr);
	auto connected = RunBlocking(ctx, conn->Connect(
		tcp::endpoint(asio::ip::make_address("127.0.0.1"), port)));
	BOOST_REQUIRE(connected);

	// Far more than the socket buffers hold, so the write waits for a peer that never reads.
	const std::string big(64 << 20, 'x');
	auto sent = RunBlocking(ctx, conn->Send(ConstBuffer(big.data(), big.size())));

	BOOST_CHECK(!sent);
	BOOST_CHECK(sent.error() == Error::Timeout);
}

BOOST_AUTO_TEST_CASE(Connection_Send_GathersMultipleBuffers)
{
	asio::io_context ctx;
	tcp::acceptor acceptor(ctx, tcp::endpoint(tcp::v4(), 0));
	const auto port = acceptor.local_endpoint().port();
	asio::co_spawn(ctx, EchoExactly(acceptor, 8), asio::detached);

	Options options = TestOptions();
	auto conn = std::make_shared<Connection>(ctx.get_executor(), options, nullptr);

	auto result = RunBlocking(ctx, [&]() -> Awaitable<Result<void>> {
		auto connectResult = co_await conn->Connect(
			tcp::endpoint(asio::ip::make_address("127.0.0.1"), port));
		if (!connectResult) co_return connectResult;

		const char first[] = "ping";
		const char second[] = "pong";
		const ConstBuffer buffers[] = {
			ConstBuffer(first, sizeof(first) - 1),
			ConstBuffer(second, sizeof(second) - 1),
		};
		auto sendResult = co_await conn->Send(std::span<const ConstBuffer>(buffers));
		if (!sendResult) co_return sendResult;

		char reply[64] = {};
		auto readResult = co_await conn->Read(MutableBuffer(reply, sizeof(reply)));
		if (!readResult) co_return readResult.error();

		BOOST_CHECK_EQUAL(std::string(reply, readResult.value()), "pingpong");
		co_return co_await conn->Close();
	}());

	BOOST_REQUIRE(result);
}

BOOST_AUTO_TEST_CASE(Connection_Read_PeerCloseAfterData_DeliversDataThenConnectionLost)
{
	asio::io_context ctx;
	tcp::acceptor acceptor(ctx, tcp::endpoint(tcp::v4(), 0));
	const auto port = acceptor.local_endpoint().port();
	asio::co_spawn(ctx, WriteThenClose(acceptor), asio::detached);

	Options options = TestOptions();
	auto conn = std::make_shared<Connection>(ctx.get_executor(), options, nullptr);

	auto result = RunBlocking(ctx, [&]() -> Awaitable<Result<void>> {
		auto connectResult = co_await conn->Connect(
			tcp::endpoint(asio::ip::make_address("127.0.0.1"), port));
		if (!connectResult) co_return connectResult;

		std::string received;
		for (;;)
		{
			char buf[16];
			auto readResult = co_await conn->Read(MutableBuffer(buf, sizeof(buf)));
			if (!readResult)
			{
				BOOST_CHECK(readResult.error() == Error::ConnectionLost);
				break;
			}
			received.append(buf, readResult.value());
		}

		BOOST_CHECK_EQUAL(received, "tail");
		co_return Result<void>{};
	}());

	BOOST_REQUIRE(result);
	BOOST_CHECK(!conn->IsConnected());
}


/// Accepts one connection and keeps it open.
/// Accepts one connection, sends one byte every 60 ms, then holds the connection open.
Awaitable<void> DripBytes(tcp::acceptor& acceptor)
{
	auto socket = co_await acceptor.async_accept(asio::use_awaitable);
	asio::steady_timer timer(co_await asio::this_coro::executor);
	for (char byte = 'a'; byte < 'e'; ++byte)
	{
		timer.expires_after(60ms);
		co_await timer.async_wait(asio::use_awaitable);
		co_await asio::async_write(socket, asio::buffer(&byte, 1), asio::use_awaitable);
	}
	timer.expires_after(5s);
	co_await timer.async_wait(asio::use_awaitable);
}

/// Connects, then reads single bytes `count` times; the first failing read's result is returned.
Awaitable<Result<void>> ReadDrippedBytes(Connection& connection, uint16_t port, int count)
{
	const auto connected = co_await connection.Connect(
		tcp::endpoint(asio::ip::make_address("127.0.0.1"), port));
	if (!connected) co_return connected.error();
	for (int i = 0; i < count; ++i)
	{
		char byte = 0;
		const auto read = co_await connection.Read(MutableBuffer(&byte, 1));
		if (!read) co_return read.error();
	}
	co_return Result<void>{};
}

Awaitable<void> HoldOnce(tcp::acceptor& acceptor)
{
	auto socket = co_await acceptor.async_accept(asio::use_awaitable);
	asio::steady_timer keepAlive(co_await asio::this_coro::executor);
	keepAlive.expires_after(std::chrono::seconds{5});
	co_await keepAlive.async_wait(asio::use_awaitable);
}

/// Accepts one connection and drops it.
Awaitable<void> CloseOnce(tcp::acceptor& acceptor)
{
	auto socket = co_await acceptor.async_accept(asio::use_awaitable);
	socket.close();
}

// Exhaustive transition table for the public API:
//
//   Disconnected + Send/Read          -> InvalidState,  Disconnected
//   Disconnected + Close              -> success,       Disconnected
//   Disconnected + Connect (refused)  -> ConnectFailed, Disconnected
//   Disconnected + Connect (timeout)  -> Timeout,       Disconnected
//   Connecting   + Cancel             -> Canceled,      Disconnected
//   Connected    + Connect            -> InvalidState,  Connected
//   Connected    + Read (peer closed) -> ConnectionLost, Disconnected
//   Connected    + Read (timeout)     -> Timeout,       Disconnected
//   Connected    + Close              -> success,       Disconnected
BOOST_AUTO_TEST_CASE(Connection_StateMachine_Transitions)
{
	using State = Connection::State;
	using Action = std::function<Awaitable<Result<void>>(Connection&, uint16_t)>;

	const auto run = [](const char* name, Options options,
		Awaitable<void> (*server)(tcp::acceptor&), const Action& action,
		State expectedState, Error expectedError)
	{
		asio::io_context ctx;
		tcp::acceptor acceptor(ctx, tcp::endpoint(tcp::v4(), 0));
		if (server) asio::co_spawn(ctx, server(acceptor), asio::detached);

		auto conn = std::make_shared<Connection>(ctx.get_executor(), std::move(options), nullptr);
		auto result = RunBlocking(ctx, action(*conn, acceptor.local_endpoint().port()));

		BOOST_TEST_CONTEXT(name)
		{
			BOOST_CHECK_EQUAL(static_cast<int>(expectedError),
				static_cast<int>(result ? Error::None : result.error()));
			BOOST_CHECK_EQUAL(static_cast<int>(expectedState),
				static_cast<int>(conn->GetState()));
		}
	};

	const auto endpoint = [](uint16_t port)
	{
		return tcp::endpoint(asio::ip::make_address("127.0.0.1"), port);
	};

	const Action sendOne = [](Connection& c, uint16_t) -> Awaitable<Result<void>>
	{
		const char data[] = "x";
		co_return co_await c.Send(ConstBuffer(data, 1));
	};

	const Action readOne = [](Connection& c, uint16_t) -> Awaitable<Result<void>>
	{
		char buf[8];
		const auto r = co_await c.Read(MutableBuffer(buf, sizeof(buf)));
		if (!r) co_return r.error();
		co_return Result<void>{};
	};

	const Action closeConn = [](Connection& c, uint16_t) -> Awaitable<Result<void>>
	{
		co_return co_await c.Close();
	};

	const Action connectOnce = [endpoint](Connection& c, uint16_t port) -> Awaitable<Result<void>>
	{
		co_return co_await c.Connect(endpoint(port));
	};

	const Action connectTwice = [endpoint](Connection& c, uint16_t port) -> Awaitable<Result<void>>
	{
		const auto first = co_await c.Connect(endpoint(port));
		if (!first) co_return first;
		co_return co_await c.Connect(endpoint(port));
	};

	const Action connectThenClose = [endpoint](Connection& c, uint16_t port) -> Awaitable<Result<void>>
	{
		const auto first = co_await c.Connect(endpoint(port));
		if (!first) co_return first;
		co_return co_await c.Close();
	};

	const Action connectThenRead = [endpoint](Connection& c, uint16_t port) -> Awaitable<Result<void>>
	{
		const auto first = co_await c.Connect(endpoint(port));
		if (!first) co_return first;
		char buf[8];
		const auto r = co_await c.Read(MutableBuffer(buf, sizeof(buf)));
		if (!r) co_return r.error();
		co_return Result<void>{};
	};

	run("Disconnected.Send", TestOptions(), nullptr, sendOne,
		State::Disconnected, Error::InvalidState);
	run("Disconnected.Read", TestOptions(), nullptr, readOne,
		State::Disconnected, Error::InvalidState);
	run("Disconnected.Close", TestOptions(), nullptr, closeConn,
		State::Disconnected, Error::None);

	run("Connected.Connect", TestOptions(), HoldOnce, connectTwice,
		State::Connected, Error::InvalidState);
	run("Connected.Close", TestOptions(), HoldOnce, connectThenClose,
		State::Disconnected, Error::None);
	run("Connected.Read.PeerClose", TestOptions(), CloseOnce, connectThenRead,
		State::Disconnected, Error::ConnectionLost);

	Options readTimeout = TestOptions();
	readTimeout.readTimeout = 100ms;
	run("Connected.Read.Timeout", std::move(readTimeout), HoldOnce, connectThenRead,
		State::Disconnected, Error::Timeout);

	// Refused: bind then close the listener, so nothing is listening on the port.
	{
		asio::io_context ctx;
		tcp::acceptor acceptor(ctx, tcp::endpoint(tcp::v4(), 0));
		const uint16_t port = acceptor.local_endpoint().port();
		acceptor.close();

		auto conn = std::make_shared<Connection>(ctx.get_executor(), TestOptions(), nullptr);
		const auto result = RunBlocking(ctx, conn->Connect(endpoint(port)));

		BOOST_TEST_CONTEXT("Disconnected.Connect.Refused")
		{
			BOOST_REQUIRE(!result);
			BOOST_CHECK_MESSAGE(result.error() == Error::ConnectFailed,
				"unexpected error: " << network::ToString(result.error())
					<< " (" << static_cast<int>(result.error()) << ")");
			BOOST_CHECK(conn->GetState() == State::Disconnected);
		}
	}

	// Timeout during an unanswered local TLS handshake.
	{
		asio::io_context ctx;
		tcp::acceptor acceptor(ctx, endpoint(0));
		Options options = TestOptions();
		options.connectTimeout = 100ms;
		auto tls = std::make_shared<ssl::context>(ssl::context::tls_client);
		auto conn = std::make_shared<Connection>(ctx.get_executor(), std::move(options), tls);
		const auto result = RunBlocking(ctx,
			conn->Connect(acceptor.local_endpoint()));

		BOOST_TEST_CONTEXT("Disconnected.Connect.Timeout")
		{
			BOOST_REQUIRE(!result);
			BOOST_CHECK(result.error() == Error::Timeout);
			BOOST_CHECK(conn->GetState() == State::Disconnected);
		}
	}

	// Cancel while the connect is still pending.
	{
		asio::io_context ctx;
		tcp::acceptor acceptor(ctx, endpoint(0));
		Options options = TestOptions();
		options.connectTimeout = 5s;
		auto tls = std::make_shared<ssl::context>(ssl::context::tls_client);
		auto conn = std::make_shared<Connection>(ctx.get_executor(), std::move(options), tls);

		asio::co_spawn(ctx, CancelAfter(*conn, 50ms), asio::detached);

		const auto result = RunBlocking(ctx,
			conn->Connect(acceptor.local_endpoint()));

		BOOST_TEST_CONTEXT("Connecting.Cancel")
		{
			BOOST_REQUIRE(!result);
			BOOST_CHECK(result.error() == Error::Canceled);
			BOOST_CHECK(conn->GetState() == State::Disconnected);
		}
	}
}

// Each read takes 60 ms and the timeout is 150 ms; the four reads take 240 ms in total, so the timeout must apply per read.
BOOST_AUTO_TEST_CASE(Connection_Read_TimeoutAppliesPerRead)
{
	asio::io_context ctx;
	tcp::acceptor acceptor(ctx, tcp::endpoint(tcp::v4(), 0));
	asio::co_spawn(ctx, DripBytes(acceptor), asio::detached);

	Options options = TestOptions();
	options.readTimeout = 150ms;
	auto conn = std::make_shared<Connection>(ctx.get_executor(), std::move(options), nullptr);
	const auto result = RunBlocking(ctx, ReadDrippedBytes(*conn, acceptor.local_endpoint().port(), 4));

	BOOST_CHECK(result);
	BOOST_CHECK(conn->GetState() == Connection::State::Connected);
}

// The server sends four bytes and then goes silent: the fifth read must still time out after earlier reads re-armed the watch.
BOOST_AUTO_TEST_CASE(Connection_Read_TimeoutFiresAfterEarlierReads)
{
	asio::io_context ctx;
	tcp::acceptor acceptor(ctx, tcp::endpoint(tcp::v4(), 0));
	asio::co_spawn(ctx, DripBytes(acceptor), asio::detached);

	Options options = TestOptions();
	options.readTimeout = 150ms;
	auto conn = std::make_shared<Connection>(ctx.get_executor(), std::move(options), nullptr);
	const auto result = RunBlocking(ctx, ReadDrippedBytes(*conn, acceptor.local_endpoint().port(), 5));

	BOOST_REQUIRE(!result);
	BOOST_CHECK(result.error() == Error::Timeout);
	BOOST_CHECK(conn->GetState() == Connection::State::Disconnected);
}

namespace
{

/// Connects to the loopback listener; the coroutine that accepts on it must already be spawned on ctx.
std::shared_ptr<Connection> ConnectTo(asio::io_context& ctx, const tcp::acceptor& acceptor, const Options& options)
{
	auto conn = std::make_shared<Connection>(ctx.get_executor(), options, nullptr);
	auto connected = RunBlocking(ctx, conn->Connect(acceptor.local_endpoint()));
	BOOST_REQUIRE(connected);
	return conn;
}

} // namespace

BOOST_AUTO_TEST_CASE(Connection_ReadCap_FailsReadAtCapWithTimeout)
{
	asio::io_context ctx;
	tcp::acceptor acceptor(ctx, tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0));
	asio::co_spawn(ctx, AcceptAndHold(acceptor), asio::detached);
	Options options = TestOptions();
	options.readTimeout = 5s;
	auto conn = ConnectTo(ctx, acceptor, options);

	const auto start = std::chrono::steady_clock::now();
	conn->SetReadCap(start + 200ms);
	char data[1];
	auto result = RunBlocking(ctx, conn->Read(asio::buffer(data)));

	BOOST_CHECK(!result);
	BOOST_CHECK(result.error() == Error::Timeout);
	BOOST_CHECK(std::chrono::steady_clock::now() - start < 2s);
}

BOOST_AUTO_TEST_CASE(Connection_ReadCap_PastCapFailsBufferedData)
{
	asio::io_context ctx;
	tcp::acceptor acceptor(ctx, tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0));
	// The byte is sent at once and waits in the socket buffer before the read is issued.
	asio::co_spawn(ctx, Trickle(acceptor, 0ms, 1), asio::detached);
	Options options = TestOptions();
	options.readTimeout = 5s;
	auto conn = ConnectTo(ctx, acceptor, options);
	RunBlocking(ctx, ActAfter(100ms, [] {}));

	conn->SetReadCap(std::chrono::steady_clock::now() - 1s);
	char data[1];
	auto result = RunBlocking(ctx, conn->Read(asio::buffer(data)));

	BOOST_CHECK(!result);
	BOOST_CHECK(result.error() == Error::Timeout);
}

BOOST_AUTO_TEST_CASE(Connection_ReadCap_EarlierCapMovesPendingWake)
{
	asio::io_context ctx;
	tcp::acceptor acceptor(ctx, tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0));
	asio::co_spawn(ctx, AcceptAndHold(acceptor), asio::detached);
	Options options = TestOptions();
	options.readTimeout = 5s;
	auto conn = ConnectTo(ctx, acceptor, options);

	// The read is already waiting for its 5 s timeout when the cap moves to 150 ms from now.
	asio::co_spawn(ctx, ActAfter(50ms, [conn]
	{
		conn->SetReadCap(std::chrono::steady_clock::now() + 150ms);
	}), asio::detached);
	const auto start = std::chrono::steady_clock::now();
	char data[1];
	auto result = RunBlocking(ctx, conn->Read(asio::buffer(data)));

	BOOST_CHECK(!result);
	BOOST_CHECK(result.error() == Error::Timeout);
	BOOST_CHECK(std::chrono::steady_clock::now() - start < 2s);
}

BOOST_AUTO_TEST_CASE(Connection_ReadCap_PastCapFailsAtOnce)
{
	asio::io_context ctx;
	tcp::acceptor acceptor(ctx, tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0));
	asio::co_spawn(ctx, AcceptAndHold(acceptor), asio::detached);
	Options options = TestOptions();
	options.readTimeout = 5s;
	auto conn = ConnectTo(ctx, acceptor, options);

	const auto start = std::chrono::steady_clock::now();
	conn->SetReadCap(start - 1s);
	char data[1];
	auto result = RunBlocking(ctx, conn->Read(asio::buffer(data)));

	BOOST_CHECK(result.error() == Error::Timeout);
	BOOST_CHECK(std::chrono::steady_clock::now() - start < 1s);
}

BOOST_AUTO_TEST_CASE(Connection_ReadCap_BoundsReadWithZeroReadTimeout)
{
	asio::io_context ctx;
	tcp::acceptor acceptor(ctx, tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0));
	asio::co_spawn(ctx, AcceptAndHold(acceptor), asio::detached);
	Options options = TestOptions();
	options.readTimeout = 0ms;
	auto conn = ConnectTo(ctx, acceptor, options);

	const auto start = std::chrono::steady_clock::now();
	conn->SetReadCap(start + 200ms);
	char data[1];
	auto result = RunBlocking(ctx, conn->Read(asio::buffer(data)));

	BOOST_CHECK(result.error() == Error::Timeout);
	BOOST_CHECK(std::chrono::steady_clock::now() - start < 2s);
}

BOOST_AUTO_TEST_CASE(Connection_ReadCap_CancelDuringCappedReadReturnsCanceled)
{
	asio::io_context ctx;
	tcp::acceptor acceptor(ctx, tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0));
	asio::co_spawn(ctx, AcceptAndHold(acceptor), asio::detached);
	Options options = TestOptions();
	options.readTimeout = 5s;
	auto conn = ConnectTo(ctx, acceptor, options);

	const auto start = std::chrono::steady_clock::now();
	conn->SetReadCap(start + 5s);
	asio::co_spawn(ctx, CancelAfter(*conn, 100ms), asio::detached);
	char data[1];
	auto result = RunBlocking(ctx, conn->Read(asio::buffer(data)));

	BOOST_CHECK(result.error() == Error::Canceled);
	BOOST_CHECK(std::chrono::steady_clock::now() - start < 2s);
}

BOOST_AUTO_TEST_CASE(Connection_ReadCap_HugeReadTimeoutDoesNotOverflow)
{
	asio::io_context ctx;
	tcp::acceptor acceptor(ctx, tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0));
	asio::co_spawn(ctx, AcceptAndHold(acceptor), asio::detached);
	Options options = TestOptions();
	// ArticleTimeout is an int of seconds, so this is the largest value a config can give.
	options.readTimeout = std::chrono::milliseconds{static_cast<int64_t>(INT32_MAX) * 1000};
	auto conn = ConnectTo(ctx, acceptor, options);

	const auto start = std::chrono::steady_clock::now();
	conn->SetReadCap(start + 200ms);
	char data[1];
	auto result = RunBlocking(ctx, conn->Read(asio::buffer(data)));

	BOOST_CHECK(result.error() == Error::Timeout);
	BOOST_CHECK(std::chrono::steady_clock::now() - start < 2s);
}

BOOST_AUTO_TEST_CASE(ConnectionCloseKeepsCancellationForCaller)
{
	asio::io_context ctx;
	auto conn = std::make_shared<Connection>(ctx.get_executor(), TestOptions(), nullptr);
	asio::cancellation_signal signal;

	auto fut = asio::co_spawn(ctx, CloseThenAwaitAfterCancel(*conn, signal), asio::use_future);
	ctx.run();

	BOOST_CHECK(fut.get());
}

BOOST_AUTO_TEST_CASE(Connection_CancelDuringRead_ReturnsCanceledNotTimeout)
{
	asio::io_context ctx;
	tcp::acceptor acceptor(ctx, tcp::endpoint(tcp::v4(), 0));
	const auto port = acceptor.local_endpoint().port();
	asio::co_spawn(ctx, HoldOnce(acceptor), asio::detached);

	Options options = TestOptions();
	options.readTimeout = 5s;
	auto conn = std::make_shared<Connection>(ctx.get_executor(), options, nullptr);
	auto connected = RunBlocking(ctx, conn->Connect(
		tcp::endpoint(asio::ip::make_address("127.0.0.1"), port)));
	BOOST_REQUIRE(connected);

	asio::co_spawn(ctx, CancelAfter(*conn, 50ms), asio::detached);
	char buf[8];
	auto result = RunBlocking(ctx, conn->Read(MutableBuffer(buf, sizeof(buf))));

	BOOST_REQUIRE(!result);
	BOOST_CHECK(result.error() == Error::Canceled);
	BOOST_CHECK(!conn->IsConnected());
}

BOOST_AUTO_TEST_CASE(Connection_CancelFromForeignThread_ReturnsCanceled)
{
	asio::io_context ctx;
	tcp::acceptor acceptor(ctx, tcp::endpoint(tcp::v4(), 0));
	const auto port = acceptor.local_endpoint().port();
	asio::co_spawn(ctx, HoldOnce(acceptor), asio::detached);

	Options options = TestOptions();
	options.readTimeout = 5s;
	auto conn = std::make_shared<Connection>(ctx.get_executor(), options, nullptr);
	auto connected = RunBlocking(ctx, conn->Connect(
		tcp::endpoint(asio::ip::make_address("127.0.0.1"), port)));
	BOOST_REQUIRE(connected);

	std::thread canceller{[conn]
	{
		std::this_thread::sleep_for(50ms);
		conn->Cancel();
	}};
	char buf[8];
	auto result = RunBlocking(ctx, conn->Read(MutableBuffer(buf, sizeof(buf))));
	canceller.join();

	BOOST_REQUIRE(!result);
	BOOST_CHECK(result.error() == Error::Canceled);
	BOOST_CHECK(!conn->IsConnected());
}

// Cancel() on a non-owned object only sets the flag and must not throw; later operations still return Canceled.
BOOST_AUTO_TEST_CASE(Connection_CancelWithoutSharedOwnerDoesNotTerminate)
{
	asio::io_context ctx;
	Connection conn(ctx.get_executor(), TestOptions(), nullptr);
	conn.Cancel();

	auto connected = RunBlocking(ctx, conn.Connect(tcp::endpoint(asio::ip::make_address("127.0.0.1"), 9)));

	BOOST_REQUIRE(!connected);
	BOOST_CHECK(connected.error() == Error::Canceled);
}

// Test-only self-signed certificate and key (same pair as tests/network/http/HttpClientTls.cpp).
constexpr const char* BURST_CERT = R"PEM(-----BEGIN CERTIFICATE-----
MIIBejCCASCgAwIBAgIUYo1kV6gxncYMZM2tK/x1D85Is0cwCgYIKoZIzj0EAwIw
FDESMBAGA1UEAwwJbG9jYWxob3N0MCAXDTI2MTExMTA2NDAwMloYDzIxMjYxMDE4
MDY0MDAyWjAUMRIwEAYDVQQDDAlsb2NhbGhvc3QwWTATBgcqhkjOPQIBBggqhkjO
PQMBBwNCAAQ8EwVMyjBgNsSZM+tF6vetIxJywZNpiiUy+qr56yHmt8ImxGWlRKlI
BkigrzjWNrevuD6wEtqrO5A2ZF0/DINDo04wTDAdBgNVHQ4EFgQUkrifYtDZaDgk
E8cUC/bC5ukLT/gwDwYDVR0TAQH/BAUwAwEB/zAaBgNVHREEEzARgglsb2NhbGhv
c3SHBH8AAAEwCgYIKoZIzj0EAwIDSAAwRQIhAOd1DIoC90lugyee8A3VxTkuORvB
xx/J7ewas8BG5EBaAiA6/N60082yZkydR7KHq6LVO2T8cZP92wJOOQpZhcyLgg==
-----END CERTIFICATE-----
)PEM";

constexpr const char* BURST_KEY = R"PEM(-----BEGIN PRIVATE KEY-----
MIGHAgEAMBMGByqGSM49AgEGCCqGSM49AwEHBG0wawIBAQQgYHaYG3QfKWuGGpYz
76EJUbMVVQga3qPNWjYeWJ1EqeGhRANCAAQ8EwVMyjBgNsSZM+tF6vetIxJywZNp
iiUy+qr56yHmt8ImxGWlRKlIBkigrzjWNrevuD6wEtqrO5A2ZF0/DIND
-----END PRIVATE KEY-----
)PEM";

/// Byte i of every TLS test payload, so a lost, repeated or reordered byte shows up in the comparison.
std::string TlsPattern(size_t bytes)
{
	std::string pattern(bytes, '\0');
	for (size_t i = 0; i < bytes; ++i)
		pattern[i] = static_cast<char>('a' + i % 26);
	return pattern;
}

void UseBurstCertificate(ssl::context& sslCtx)
{
	sslCtx.use_certificate_chain(asio::buffer(std::string_view(BURST_CERT)));
	sslCtx.use_private_key(asio::buffer(std::string_view(BURST_KEY)), ssl::context::pem);
}

/// Accepts one TLS client and sends `bytes` of payload in one write; a 256 KiB output buffer lets the records share socket writes.
Awaitable<void> ServeTlsBurst(tcp::acceptor& acceptor, ssl::context& sslCtx, size_t bytes)
{
	constexpr size_t SERVER_OUTPUT_BUFFER = size_t{256} * 1024;
	ssl::stream<tcp::socket> stream(co_await acceptor.async_accept(asio::use_awaitable), sslCtx,
		0, SERVER_OUTPUT_BUFFER);
	co_await stream.async_handshake(ssl::stream_base::server, asio::use_awaitable);
	const std::string payload = TlsPattern(bytes);
	co_await asio::async_write(stream, asio::buffer(payload), asio::use_awaitable);
	boost::system::error_code ec;
	co_await stream.async_shutdown(asio::redirect_error(asio::use_awaitable, ec));
}

/// Sends the payload, then bytes that are not a TLS record, so the client fails after the payload.
Awaitable<void> ServeTlsThenGarbage(tcp::acceptor& acceptor, ssl::context& sslCtx, size_t bytes)
{
	ssl::stream<tcp::socket> stream(co_await acceptor.async_accept(asio::use_awaitable), sslCtx);
	co_await stream.async_handshake(ssl::stream_base::server, asio::use_awaitable);
	const std::string payload = TlsPattern(bytes);
	co_await asio::async_write(stream, asio::buffer(payload), asio::use_awaitable);
	const std::string garbage = "GARBAGE NOT A TLS RECORD\r\n";
	co_await asio::async_write(stream.next_layer(), asio::buffer(garbage), asio::use_awaitable);
}

std::shared_ptr<Connection> ConnectTlsClient(asio::io_context& ctx, tcp::acceptor& acceptor)
{
	auto tls = std::make_shared<ssl::context>(ssl::context::tls_client);
	auto conn = std::make_shared<Connection>(ctx.get_executor(), TestOptions(), tls);
	BOOST_REQUIRE(RunBlocking(ctx, conn->Connect(acceptor.local_endpoint())));
	return conn;
}

/// Reads `expected` bytes through `chunk`-sized buffers and compares them with TlsPattern.
void ExpectPattern(asio::io_context& ctx, Connection& conn, size_t expected, size_t chunk)
{
	std::string received;
	std::vector<char> data(chunk);
	while (received.size() < expected)
	{
		const size_t want = std::min(chunk, expected - received.size());
		const auto n = RunBlocking(ctx, conn.Read(asio::buffer(data.data(), want)));
		BOOST_REQUIRE(n);
		BOOST_REQUIRE(n.value() > 0);
		received.append(data.data(), n.value());
	}
	BOOST_CHECK(received == TlsPattern(expected));
}

// Reads return what the TLS engine has decrypted, so a burst may take several calls; the bytes must still arrive in order.
BOOST_AUTO_TEST_CASE(Connection_TlsReadDeliversBurstInFull)
{
	constexpr size_t BURST = 64 * 1024; // four 16 KiB TLS records
	asio::io_context ctx;
	ssl::context serverCtx{ssl::context::tls_server};
	serverCtx.use_certificate_chain(asio::buffer(std::string_view(BURST_CERT)));
	serverCtx.use_private_key(asio::buffer(std::string_view(BURST_KEY)), ssl::context::pem);
	tcp::acceptor acceptor(ctx, tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0));
	asio::co_spawn(ctx, ServeTlsBurst(acceptor, serverCtx, BURST), asio::detached);

	auto tls = std::make_shared<ssl::context>(ssl::context::tls_client);
	auto conn = std::make_shared<Connection>(ctx.get_executor(), TestOptions(), tls);
	const auto connected = RunBlocking(ctx, conn->Connect(acceptor.local_endpoint()));
	BOOST_REQUIRE(connected);

	std::vector<char> data(BURST + 1024);
	const auto first = RunBlocking(ctx, conn->Read(asio::buffer(data)));
	BOOST_REQUIRE(first);
	BOOST_REQUIRE(first.value() > 0);

	size_t total = first.value();
	while (total < BURST)
	{
		const auto n = RunBlocking(ctx, conn->Read(asio::buffer(data.data() + total, data.size() - total)));
		BOOST_REQUIRE(n);
		BOOST_REQUIRE(n.value() > 0);
		total += n.value();
	}

	BOOST_CHECK_EQUAL(total, BURST);
}

// Small caller buffers cut the burst mid-record; the bytes must still match in order, then end of stream follows.
BOOST_AUTO_TEST_CASE(Connection_TlsReadKeepsBytesAcrossSmallBuffersThenEof)
{
	constexpr size_t BURST = 100000; // not a multiple of the 16 KiB record size
	asio::io_context ctx;
	ssl::context serverCtx{ssl::context::tls_server};
	UseBurstCertificate(serverCtx);
	tcp::acceptor acceptor(ctx, tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0));
	asio::co_spawn(ctx, ServeTlsBurst(acceptor, serverCtx, BURST), asio::detached);

	auto conn = ConnectTlsClient(ctx, acceptor);
	ExpectPattern(ctx, *conn, BURST, 7000);

	std::vector<char> data(64);
	BOOST_CHECK(!RunBlocking(ctx, conn->Read(asio::buffer(data))));
}

// The bytes before a protocol error are delivered first; the error is reported by a later read.
BOOST_AUTO_TEST_CASE(Connection_TlsReadDeliversBytesBeforeProtocolError)
{
	constexpr size_t BURST = 40000;
	asio::io_context ctx;
	ssl::context serverCtx{ssl::context::tls_server};
	UseBurstCertificate(serverCtx);
	tcp::acceptor acceptor(ctx, tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0));
	asio::co_spawn(ctx, ServeTlsThenGarbage(acceptor, serverCtx, BURST), asio::detached);

	auto conn = ConnectTlsClient(ctx, acceptor);
	ExpectPattern(ctx, *conn, BURST, 16384);

	std::vector<char> data(64);
	BOOST_CHECK(!RunBlocking(ctx, conn->Read(asio::buffer(data))));
}

/// Accepts one TLS client, writes `bytes` of payload, then holds the connection open.
Awaitable<void> ServeTlsThenHold(tcp::acceptor& acceptor, ssl::context& sslCtx, size_t bytes)
{
	ssl::stream<tcp::socket> stream(co_await acceptor.async_accept(asio::use_awaitable), sslCtx);
	co_await stream.async_handshake(ssl::stream_base::server, asio::use_awaitable);
	const std::string payload = TlsPattern(bytes);
	co_await asio::async_write(stream, asio::buffer(payload), asio::use_awaitable);
	asio::steady_timer timer(co_await asio::this_coro::executor);
	timer.expires_after(10s);
	co_await timer.async_wait(asio::as_tuple(asio::use_awaitable));
}

/// Sends `bytes` as one complete TLS record, then a record header promising 16 KiB of which only 3 bytes follow; holds open.
Awaitable<void> ServeTlsPartialRecord(tcp::acceptor& acceptor, ssl::context& sslCtx, size_t bytes)
{
	ssl::stream<tcp::socket> stream(co_await acceptor.async_accept(asio::use_awaitable), sslCtx);
	co_await stream.async_handshake(ssl::stream_base::server, asio::use_awaitable);
	const std::string payload = TlsPattern(bytes);
	co_await asio::async_write(stream, asio::buffer(payload), asio::use_awaitable);
	const std::string partialRecord("\x17\x03\x03\x40\x00" "abc", 8);
	co_await asio::async_write(stream.next_layer(), asio::buffer(partialRecord), asio::use_awaitable);
	asio::steady_timer timer(co_await asio::this_coro::executor);
	timer.expires_after(10s);
	co_await timer.async_wait(asio::as_tuple(asio::use_awaitable));
}

/// Waits `delay` on the connection's executor, so the peer's burst arrives before the read starts.
Awaitable<Result<size_t>> ReadAfter(Connection& conn, MutableBuffer buffer, std::chrono::milliseconds delay)
{
	asio::steady_timer timer(co_await asio::this_coro::executor);
	timer.expires_after(delay);
	co_await timer.async_wait(asio::use_awaitable);
	co_return co_await conn.Read(buffer);
}

// Records already received form one Read: it must return more than the 16 KiB of a single record.
BOOST_AUTO_TEST_CASE(Connection_TlsRead_ReturnsAtLeast64KiBFromBufferedRecords)
{
	constexpr size_t BURST = 80 * 1024;
	asio::io_context ctx;
	ssl::context serverCtx{ssl::context::tls_server};
	UseBurstCertificate(serverCtx);
	tcp::acceptor acceptor(ctx, tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0));
	asio::co_spawn(ctx, ServeTlsBurst(acceptor, serverCtx, BURST), asio::detached);

	auto conn = ConnectTlsClient(ctx, acceptor);
	std::vector<char> data(256 * 1024);
	auto n = RunBlocking(ctx, ReadAfter(*conn, MutableBuffer(data.data(), data.size()), 200ms));
	BOOST_REQUIRE(n);
	BOOST_CHECK(n.value() >= 64 * 1024);
	BOOST_CHECK(std::string(data.data(), n.value()) == TlsPattern(n.value()));
}

// Taking buffered records must not wait for more: a short article returns as soon as it has arrived.
BOOST_AUTO_TEST_CASE(Connection_TlsRead_ShortArticleDoesNotStall)
{
	asio::io_context ctx;
	ssl::context serverCtx{ssl::context::tls_server};
	UseBurstCertificate(serverCtx);
	tcp::acceptor acceptor(ctx, tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0));
	asio::co_spawn(ctx, ServeTlsThenHold(acceptor, serverCtx, 5000), asio::detached);

	auto conn = ConnectTlsClient(ctx, acceptor);
	std::vector<char> data(256 * 1024);
	const auto start = std::chrono::steady_clock::now();
	auto n = RunBlocking(ctx, conn->Read(MutableBuffer(data.data(), data.size())));
	BOOST_REQUIRE(n);
	BOOST_CHECK_EQUAL(n.value(), size_t{5000});
	BOOST_CHECK(std::chrono::steady_clock::now() - start < 500ms);
}

// A partial record left in the engine ends the drain as would-block, not as a stall or an error.
BOOST_AUTO_TEST_CASE(Connection_TlsRead_PartialRecordDoesNotStall)
{
	asio::io_context ctx;
	ssl::context serverCtx{ssl::context::tls_server};
	UseBurstCertificate(serverCtx);
	tcp::acceptor acceptor(ctx, tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0));
	asio::co_spawn(ctx, ServeTlsPartialRecord(acceptor, serverCtx, 10000), asio::detached);

	auto conn = ConnectTlsClient(ctx, acceptor);
	std::vector<char> data(256 * 1024);
	const auto start = std::chrono::steady_clock::now();
	auto n = RunBlocking(ctx, ReadAfter(*conn, MutableBuffer(data.data(), data.size()), 200ms));
	BOOST_REQUIRE(n);
	BOOST_CHECK_EQUAL(n.value(), size_t{10000});
	BOOST_CHECK(std::chrono::steady_clock::now() - start < 1s);
}

// Bytes gathered before the peer's close_notify are delivered first; the close is reported afterwards.
BOOST_AUTO_TEST_CASE(Connection_TlsRead_BytesBeforeEofThenConnectionLost)
{
	constexpr size_t BURST = 40000;
	asio::io_context ctx;
	ssl::context serverCtx{ssl::context::tls_server};
	UseBurstCertificate(serverCtx);
	tcp::acceptor acceptor(ctx, tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0));
	asio::co_spawn(ctx, ServeTlsBurst(acceptor, serverCtx, BURST), asio::detached);

	auto conn = ConnectTlsClient(ctx, acceptor);
	std::string received;
	std::vector<char> data(256 * 1024);
	for (;;)
	{
		auto n = RunBlocking(ctx, conn->Read(MutableBuffer(data.data(), data.size())));
		if (!n)
		{
			BOOST_CHECK(n.error() == Error::ConnectionLost);
			break;
		}
		BOOST_REQUIRE(n.value() > 0);
		received.append(data.data(), n.value());
	}
	BOOST_CHECK(received == TlsPattern(BURST));

	// The close is reported once: the failed read closed the connection, so the next read finds it not connected.
	auto after = RunBlocking(ctx, conn->Read(MutableBuffer(data.data(), data.size())));
	BOOST_REQUIRE(!after);
	BOOST_CHECK(after.error() == Error::InvalidState);
}

BOOST_AUTO_TEST_SUITE_END()
