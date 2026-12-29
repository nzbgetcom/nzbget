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

#include <chrono>
#include <memory>
#include <string>
#include <vector>

#include "../TestSupport.h"
#include "daemon/network/TcpTransport.h"
#include "daemon/network/EndpointSelector.h"
#include "daemon/network/nntp/ConnectionSlot.h"
#include "daemon/network/nntp/SessionOpener.h"

using namespace network;
using namespace network::nntp;
using namespace std::chrono_literals;

namespace
{

class FakeConnector final : public Connector
{
public:
	explicit FakeConnector(tcp::endpoint endpoint) : m_endpoint(endpoint) {}

	Awaitable<Result<std::shared_ptr<Transport>>> Connect() override
	{
		auto transport = std::make_shared<TcpTransport>(co_await asio::this_coro::executor, TestOptions());
		if (auto r = co_await transport->Connect(m_endpoint); r.has_error())
		{
			co_return r.error();
		}
		co_return std::shared_ptr<Transport>(std::move(transport));
	}

private:
	tcp::endpoint m_endpoint;
};

class FailingConnector final : public Connector
{
public:
	Awaitable<Result<std::shared_ptr<Transport>>> Connect() override { co_return Error::Timeout; }
};

} // namespace

BOOST_AUTO_TEST_SUITE(NetworkTest)

namespace
{

/** Counts the TLS context requests of a DialConnectorFactory and answers with a fixed result. */
class FakeTlsProvider final : public TlsProvider
{
public:
	Awaitable<Result<std::shared_ptr<ssl::context>>> Get(CertVerification verification, std::string cipher) override
	{
		++calls;
		lastVerification = verification;
		lastCipher = std::move(cipher);
		if (fail)
		{
			co_return Error::TlsHandshakeFailed;
		}
		co_return std::make_shared<ssl::context>(ssl::context::tls_client);
	}

	int calls{0};
	CertVerification lastVerification{CertVerification::None};
	std::string lastCipher;
	bool fail{false};
};

/** Answers every lookup with a fixed endpoint list and counts what the connector does with the cache. */
class FakeEndpointCache final : public EndpointCache
{
public:
	Awaitable<std::optional<Endpoints>> Find(std::string, uint16_t, IPVersion, Clock::time_point) override
	{
		++finds;
		co_return answer;
	}

	Awaitable<void> Store(std::string, uint16_t, IPVersion, Endpoints, Clock::time_point) override
	{
		++stores;
		co_return;
	}

	Awaitable<void> Invalidate(std::string, uint16_t, IPVersion) override
	{
		++invalidations;
		co_return;
	}

	std::optional<Endpoints> answer;
	int finds{0};
	int stores{0};
	int invalidations{0};
};

} // namespace

BOOST_AUTO_TEST_CASE(DialConnectorFactory_PlainServerNeedsNoTls)
{
	auto tls = std::make_shared<FakeTlsProvider>();
	DialConnectorFactory factory(tls);
	ServerCheck server;
	server.tls = false;
	asio::io_context ctx;
	const auto connector = factory.Make(server, ctx.get_executor());
	BOOST_REQUIRE(!connector.has_error());
	BOOST_CHECK(connector.value() != nullptr);
	BOOST_CHECK_EQUAL(tls->calls, 0);
}

// The provider is asked on Connect, not on Make: the await must run under the owner's tracking.
BOOST_AUTO_TEST_CASE(DialConnectorFactory_TlsServerAsksProviderOnConnectForItsVerificationAndCipher)
{
	auto tls = std::make_shared<FakeTlsProvider>();
	DialConnectorFactory factory(tls);
	ServerCheck server;
	server.tls = true;
	server.verification = CertVerification::Minimal;
	server.cipher = "AES256";
	server.host = "::1";
	server.port = 1;
	server.ipVersion = IPVersion::V4; // refused by the resolver, so no dial runs; the test checks the provider call
	asio::io_context ctx;
	const auto connector = factory.Make(server, ctx.get_executor());
	BOOST_REQUIRE(!connector.has_error());
	BOOST_CHECK_EQUAL(tls->calls, 0);

	RunBlocking(ctx, connector.value()->Connect());
	BOOST_CHECK_EQUAL(tls->calls, 1);
	BOOST_CHECK(tls->lastVerification == CertVerification::Minimal);
	BOOST_CHECK_EQUAL(tls->lastCipher, "AES256");
}

// The server's IP version reaches the resolver: a literal address of the other family fails before any dial.
BOOST_AUTO_TEST_CASE(DialConnectorFactory_ServerIpVersionReachesTheResolver)
{
	DialConnectorFactory factory(nullptr);
	ServerCheck server;
	server.host = "::1";
	server.port = 1;
	server.ipVersion = IPVersion::V4;
	asio::io_context ctx;
	const auto connector = factory.Make(server, ctx.get_executor());
	BOOST_REQUIRE(!connector.has_error());
	const auto connected = RunBlocking(ctx, connector.value()->Connect());
	BOOST_REQUIRE(connected.has_error());
	BOOST_CHECK(connected.error() == Error::ResolveFailed);
}

BOOST_AUTO_TEST_CASE(DialConnectorFactory_TlsServerWithoutProviderIsRefusedNotDialedAsPlain)
{
	DialConnectorFactory factory(nullptr);
	ServerCheck server;
	server.tls = true;
	asio::io_context ctx;
	const auto connector = factory.Make(server, ctx.get_executor());
	BOOST_REQUIRE(connector.has_error());
	BOOST_CHECK(connector.error() == Error::LocalFailure);
}

BOOST_AUTO_TEST_CASE(DialConnectorFactory_TlsFailureIsReturnedByConnect)
{
	auto tls = std::make_shared<FakeTlsProvider>();
	tls->fail = true;
	DialConnectorFactory factory(tls);
	ServerCheck server;
	server.tls = true;
	asio::io_context ctx;
	const auto connector = factory.Make(server, ctx.get_executor());
	BOOST_REQUIRE(!connector.has_error());
	const auto connected = RunBlocking(ctx, connector.value()->Connect());
	BOOST_REQUIRE(connected.has_error());
	BOOST_CHECK(connected.error() == Error::TlsHandshakeFailed);
}

// An out-of-range port must not be narrowed onto another port by the cache key.
BOOST_AUTO_TEST_CASE(DialConnector_PortOutOfRangeIsRefusedBeforeTheCache)
{
	asio::io_context ctx;
	auto cache = std::make_shared<FakeEndpointCache>();
	cache->answer = Endpoints{Loopback(1)};
	DialConnectorFactory factory(nullptr, cache);
	ServerCheck server;
	server.host = "news.nzbget-test.invalid";
	server.port = 65537;
	const auto connector = factory.Make(server, ctx.get_executor());
	BOOST_REQUIRE(!connector.has_error());

	const auto connected = RunBlocking(ctx, connector.value()->Connect());

	BOOST_REQUIRE(connected.has_error());
	BOOST_CHECK(connected.error() == Error::ResolveFailed);
	BOOST_CHECK_EQUAL(cache->finds, 0);
}

namespace
{

/** Stands in for the selector's dial: counts the calls and answers with an endpoint that is never dialed. */
Awaitable<Result<DialedTransport>> AnswerDial(Executor executor, int& dials)
{
	++dials;
	co_return DialedTransport{std::make_shared<TcpTransport>(executor, Options{}),
		Loopback(119)};
}

}

// With a selector, the connector dials through it: the address choice is the selector's, not the staggered race's.
BOOST_AUTO_TEST_CASE(DialConnector_DialsThroughSelectorWhenGiven)
{
	asio::io_context ctx;
	int dials = 0;
	auto selector = std::make_shared<EndpointSelector>(Executor{ctx.get_executor()},
		[&dials](Executor executor, Endpoints, Options, std::shared_ptr<ssl::context>, std::chrono::milliseconds)
		{ return AnswerDial(executor, dials); });
	DialConnectorFactory factory(nullptr, nullptr, selector);
	ServerCheck server;
	server.host = "127.0.0.1";
	server.port = 119;
	const auto connector = factory.Make(server, ctx.get_executor());
	BOOST_REQUIRE(!connector.has_error());

	const auto connected = RunBlocking(ctx, connector.value()->Connect());

	BOOST_CHECK(!connected.has_error());
	BOOST_CHECK_EQUAL(dials, 1);
}

BOOST_AUTO_TEST_CASE(SessionOpener_ReportsConnectFailure)
{
	asio::io_context ctx;
	FailingConnector connector;

	auto opened = RunBlocking(ctx, OpenSession(connector, "user", "pass", std::chrono::milliseconds{5000}, {}));

	BOOST_REQUIRE(!opened.Ok());
	BOOST_CHECK(opened.client == nullptr);
	BOOST_CHECK(opened.outcome.phase == Phase::Connect);
	BOOST_CHECK(opened.outcome.error == Error::Timeout);
	BOOST_CHECK_EQUAL(opened.outcome.Describe("test server", "news.example.com"),
					  "Connection to test server (news.example.com) failed: " + std::string(ToString(Error::Timeout)));
}

BOOST_AUTO_TEST_SUITE_END()
