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
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */

#include "nzbget.h"

#include <boost/test/unit_test.hpp>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/io_context.hpp>

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <vector>

#include "../TestSupport.h"
#include "ArticleDecoder.h"
#include "NntpClient.h"
#include "daemon/network/TcpTransport.h"

using namespace network;
using namespace network::nntp;
using namespace std::chrono_literals;

BOOST_AUTO_TEST_SUITE(NetworkTest)

namespace
{

/** Replays scripted bytes and keeps what the client sends; no socket is involved. */
class FakeTransport final : public Transport
{
public:
	explicit FakeTransport(std::string input, tcp::endpoint endpoint = {})
		: m_input(std::move(input)), m_endpoint(endpoint)
	{
	}

	void SetReadCap(std::optional<std::chrono::steady_clock::time_point>) override {}
	Awaitable<Result<size_t>> Read(MutableBuffer buffer) override
	{
		if (m_position == m_input.size())
		{
			co_return Error::ConnectionLost;
		}
		const size_t count = std::min(buffer.size(), m_input.size() - m_position);
		std::memcpy(buffer.data(), m_input.data() + m_position, count);
		m_position += count;
		co_return count;
	}

	Awaitable<Result<void>> Send(ConstBuffer buffer) override
	{
		m_sent.append(static_cast<const char*>(buffer.data()), buffer.size());
		co_return Result<void>{};
	}

	Awaitable<Result<void>> Close() override { co_return Result<void>{}; }
	tcp::endpoint LocalEndpoint() override { return m_endpoint; }
	void Cancel() noexcept override { ++m_cancels; }

	std::string m_sent;
	int m_cancels{0};

private:
	std::string m_input;
	tcp::endpoint m_endpoint;
	size_t m_position{0};
};

} // namespace

// The client depends on the Transport port only: a scripted stream is enough to run a command.
BOOST_AUTO_TEST_CASE(NntpClient_RunsCommandOnTransportPort)
{
	asio::io_context ctx;
	auto transport = std::make_shared<FakeTransport>("200 ready\r\n211 1 1 1 alt.test\r\n");
	auto client = std::make_shared<NntpClient>(transport);
	const auto result = RunBlocking(ctx,
									[client]() -> Awaitable<Result<void>>
									{
										if (auto greeted = co_await client->ReadReply(); greeted.has_error())
											co_return greeted.error();
										co_return co_await client->JoinGroup("alt.test");
									}());
	BOOST_REQUIRE(!result.has_error());
	BOOST_CHECK_EQUAL(transport->m_sent, "GROUP alt.test\r\n");
}

// The listener sees every byte read off the wire, the status line and headers included, not only the status.
BOOST_AUTO_TEST_CASE(NntpClient_ReceivedListenerCountsEveryByteRead)
{
	asio::io_context ctx;
	const std::string input = "200 ready\r\nSubject: test\r\n\r\n";
	auto client = std::make_shared<NntpClient>(std::make_shared<FakeTransport>(input));
	size_t received = 0;
	client->SetReceivedListener([&received](size_t bytes) { received += bytes; });
	const auto result = RunBlocking(ctx,
									[client]() -> Awaitable<Result<void>>
									{
										if (auto greeted = co_await client->ReadReply(); greeted.has_error())
											co_return greeted.error();
										co_return Result<void>{};
									}());
	BOOST_REQUIRE(!result.has_error());
	BOOST_CHECK_EQUAL(received, input.size());
}

BOOST_AUTO_TEST_CASE(NntpClient_AbortCancelsTransport)
{
	auto transport = std::make_shared<FakeTransport>("");
	NntpClient client(transport);
	client.Abort();
	BOOST_CHECK_EQUAL(transport->m_cancels, 1);
}

BOOST_AUTO_TEST_CASE(NntpClient_TransportPortClosesAndReportsLocalEndpoint)
{
	asio::io_context ctx;
	const tcp::endpoint expected(asio::ip::make_address("127.0.0.1"), 12345);
	auto fake = std::make_shared<FakeTransport>("", expected);
	Transport& transport = *fake;
	const auto result = RunBlocking(ctx,
									[&transport]() -> Awaitable<Result<void>>
									{
										auto closed = co_await transport.Close();
										co_return closed;
									}());
	BOOST_REQUIRE(!result.has_error());
	BOOST_CHECK(transport.LocalEndpoint() == expected);
}

BOOST_AUTO_TEST_CASE(NntpClient_EndOfTransportIsConnectionLost)
{
	asio::io_context ctx;
	auto client = std::make_shared<NntpClient>(std::make_shared<FakeTransport>(""));
	const auto result = RunBlocking(ctx,
									[client]() -> Awaitable<Result<void>>
									{
										if (auto reply = co_await client->ReadReply(); reply.has_error())
											co_return reply.error();
										co_return Result<void>{};
									}());
	BOOST_REQUIRE(result.has_error());
	BOOST_CHECK(result.error() == Error::ConnectionLost);
}

BOOST_AUTO_TEST_SUITE_END()
