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
#include <string>
#include <thread>
#include <vector>

#include "daemon/network/Connection.h"
#include "daemon/network/EndpointSelector.h"
#include "daemon/network/nntp/ConnectionSlot.h"
#include "daemon/network/nntp/SessionOpener.h"

using namespace network;
using namespace network::nntp;
using namespace std::chrono_literals;

namespace
{

// Sends replies[0] as the greeting, then one reply per client line. Blocking, runs on its own thread.
class ScriptServer
{
public:
	explicit ScriptServer(std::vector<std::string> replies)
		: m_acceptor(m_context, {asio::ip::make_address("127.0.0.1"), 0}), m_replies(std::move(replies)),
		  m_thread([this] { Run(); })
	{
	}

	~ScriptServer() { m_thread.join(); }

	ScriptServer(const ScriptServer&) = delete;
	ScriptServer& operator=(const ScriptServer&) = delete;

	tcp::endpoint Endpoint() const { return m_acceptor.local_endpoint(); }

private:
	void Run()
	{
		try
		{
			tcp::socket socket(m_context);
			m_acceptor.accept(socket);
			asio::write(socket, asio::buffer(m_replies.front()));
			for (size_t i = 1; i < m_replies.size(); ++i)
			{
				asio::read_until(socket, m_input, "\n");
				m_input.consume(m_input.size());
				asio::write(socket, asio::buffer(m_replies[i]));
			}
			// Keep the connection open until the client closes it.
			boost::system::error_code ec;
			asio::read(socket, m_input, ec);
		}
		catch (const std::exception&)
		{
			// The client closed early.
		}
	}

	asio::io_context m_context;
	tcp::acceptor m_acceptor;
	std::vector<std::string> m_replies;
	asio::streambuf m_input;
	std::thread m_thread;
};

template <typename Awaitable> auto RunBlocking(asio::io_context& ctx, Awaitable&& awaitable)
{
	ctx.restart();
	auto fut = asio::co_spawn(ctx, std::forward<Awaitable>(awaitable), asio::use_future);
	std::thread stopper{[&ctx, &fut]
						{
							fut.wait();
							ctx.stop();
						}};
	ctx.run();
	stopper.join();
	return fut.get();
}

Options TestOptions()
{
	Options options;
	options.connectTimeout = 5s;
	options.readTimeout = 2s;
	options.writeTimeout = 2s;
	return options;
}

class FakeConnector final : public Connector
{
public:
	explicit FakeConnector(tcp::endpoint endpoint) : m_endpoint(endpoint) {}

	Awaitable<Result<std::shared_ptr<Transport>>> Connect() override
	{
		auto connection = std::make_shared<Connection>(co_await asio::this_coro::executor, TestOptions(), nullptr);
		if (auto r = co_await connection->Connect(m_endpoint); r.has_error())
		{
			co_return r.error();
		}
		co_return connection;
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

BOOST_AUTO_TEST_SUITE(SessionOpenerSuite)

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
	server.host = "127.0.0.1";
	server.port = 1; // refused at once; the test only checks what the provider was asked before the dial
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

// The host is not a literal address and has no DNS here: connecting proves the cached endpoint was used, not resolved.
BOOST_AUTO_TEST_CASE(DialConnector_CachedEndpointsAreDialedWithoutResolving)
{
	asio::io_context ctx;
	tcp::acceptor acceptor{ctx, tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0)};
	auto cache = std::make_shared<FakeEndpointCache>();
	cache->answer = Endpoints{acceptor.local_endpoint()};
	DialConnectorFactory factory(nullptr, cache);
	ServerCheck server;
	server.host = "news.nzbget-test.invalid";
	server.port = acceptor.local_endpoint().port();
	const auto connector = factory.Make(server, ctx.get_executor());
	BOOST_REQUIRE(!connector.has_error());

	const auto connected = RunBlocking(ctx, connector.value()->Connect());

	BOOST_CHECK(!connected.has_error());
	BOOST_CHECK_EQUAL(cache->finds, 1);
	BOOST_CHECK_EQUAL(cache->stores, 0);
	BOOST_CHECK_EQUAL(cache->invalidations, 0);
}

// An out-of-range port must not be narrowed onto another port by the cache key.
BOOST_AUTO_TEST_CASE(DialConnector_PortOutOfRangeIsRefusedBeforeTheCache)
{
	asio::io_context ctx;
	auto cache = std::make_shared<FakeEndpointCache>();
	cache->answer = Endpoints{tcp::endpoint(asio::ip::make_address("127.0.0.1"), 1)};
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

// A dial that fails on the cached endpoints drops them, so the next dial resolves the host again.
BOOST_AUTO_TEST_CASE(DialConnector_FailedDialInvalidatesTheCachedEndpoints)
{
	asio::io_context ctx;
	tcp::acceptor closed{ctx, tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0)};
	const auto refused = closed.local_endpoint();
	closed.close();
	auto cache = std::make_shared<FakeEndpointCache>();
	cache->answer = Endpoints{refused};
	DialConnectorFactory factory(nullptr, cache);
	ServerCheck server;
	server.host = "news.nzbget-test.invalid";
	server.port = refused.port();
	const auto connector = factory.Make(server, ctx.get_executor());
	BOOST_REQUIRE(!connector.has_error());

	const auto connected = RunBlocking(ctx, connector.value()->Connect());

	BOOST_CHECK(connected.has_error());
	BOOST_CHECK_EQUAL(cache->invalidations, 1);
}

namespace
{

/** Stands in for the selector's dial: counts the calls and answers with an endpoint that is never dialed. */
Awaitable<Result<EndpointSelector::Dialed>> AnswerDial(Executor executor, int& dials)
{
	++dials;
	co_return EndpointSelector::Dialed{std::make_shared<Connection>(executor, Options{}, nullptr),
		tcp::endpoint(asio::ip::make_address("127.0.0.1"), 119)};
}

}

// With a selector, the connector dials through it: the address choice is the selector's, not the staggered race's.
BOOST_AUTO_TEST_CASE(DialConnector_DialsThroughSelectorWhenGiven)
{
	asio::io_context ctx;
	int dials = 0;
	auto selector = std::make_shared<EndpointSelector>(asio::make_strand(Executor{ctx.get_executor()}),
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

BOOST_AUTO_TEST_CASE(SessionOpener_OpensWithoutCredentials)
{
	ScriptServer server({"200 ready\r\n"});
	asio::io_context ctx;
	FakeConnector connector{server.Endpoint()};

	auto opened = RunBlocking(ctx, OpenSession(connector, "", "", std::chrono::milliseconds{5000}));

	BOOST_REQUIRE(opened.Ok());
	BOOST_CHECK(opened.client != nullptr);
	BOOST_CHECK(opened.outcome.Ok());
}

// A server that never greets ends the session within the budget, as a timeout in the greeting phase.
BOOST_AUTO_TEST_CASE(SessionOpener_SilentGreetingTimesOutInGreetingPhase)
{
	ScriptServer server({""});
	asio::io_context ctx;
	FakeConnector connector{server.Endpoint()};

	auto opened = RunBlocking(ctx, OpenSession(connector, "", "", std::chrono::milliseconds{200}));

	BOOST_CHECK(!opened.Ok());
	BOOST_CHECK(opened.outcome.phase == Phase::Greeting);
	BOOST_CHECK(opened.outcome.error == Error::Timeout);
}

BOOST_AUTO_TEST_CASE(SessionOpener_CompletesAuthorization)
{
	ScriptServer server({"200 ready\r\n", "381 password required\r\n", "281 welcome\r\n"});
	asio::io_context ctx;
	FakeConnector connector{server.Endpoint()};

	auto opened = RunBlocking(ctx, OpenSession(connector, "user", "pass", std::chrono::milliseconds{5000}));

	BOOST_REQUIRE(opened.Ok());
	BOOST_CHECK(opened.outcome.Ok());
}

BOOST_AUTO_TEST_CASE(SessionOpener_ReportsConnectFailure)
{
	asio::io_context ctx;
	FailingConnector connector;

	auto opened = RunBlocking(ctx, OpenSession(connector, "user", "pass", std::chrono::milliseconds{5000}));

	BOOST_REQUIRE(!opened.Ok());
	BOOST_CHECK(opened.client == nullptr);
	BOOST_CHECK(opened.outcome.phase == Phase::Connect);
	BOOST_CHECK(opened.outcome.error == Error::Timeout);
	BOOST_CHECK_EQUAL(opened.outcome.Describe("test server", "news.example.com"),
					  "Connection to test server (news.example.com) failed: " + std::string(ToString(Error::Timeout)));
}

BOOST_AUTO_TEST_CASE(SessionOpener_ReportsGreetingFailure)
{
	ScriptServer server({"400 service unavailable\r\n"});
	asio::io_context ctx;
	FakeConnector connector{server.Endpoint()};

	auto opened = RunBlocking(ctx, OpenSession(connector, "", "", std::chrono::milliseconds{5000}));

	BOOST_REQUIRE(!opened.Ok());
	BOOST_CHECK(opened.outcome.phase == Phase::Greeting);
	BOOST_CHECK(opened.outcome.error == Error::NntpServiceUnavailable);
	BOOST_CHECK_EQUAL(opened.outcome.Describe("test server", "news.example.com"),
					  "Connection to test server (news.example.com) failed: 400 service unavailable");
}

BOOST_AUTO_TEST_CASE(SessionOpener_SlotOpenKeepsServerReply)
{
	ScriptServer server({"502 service unavailable\r\n"});
	asio::io_context ctx;
	FakeConnector connector{server.Endpoint()};
	ConnectionSlot slot{PipelineLimits{1, 4}};

	const SessionOutcome outcome = RunBlocking(ctx, slot.Open(connector, "", "", std::chrono::milliseconds{5000}));

	BOOST_CHECK(!outcome.Ok());
	BOOST_CHECK(outcome.phase == Phase::Greeting);
	BOOST_CHECK_EQUAL(outcome.code, 502);
	BOOST_CHECK_EQUAL(outcome.text, "service unavailable");
	BOOST_CHECK(!slot.IsOpen());
}

BOOST_AUTO_TEST_CASE(SessionOpener_SlotOpenKeepsAuthorizationReply)
{
	ScriptServer server({"200 ready\r\n", "381 password required\r\n", "481 bad login\r\n"});
	asio::io_context ctx;
	FakeConnector connector{server.Endpoint()};
	ConnectionSlot slot{PipelineLimits{1, 4}};

	const SessionOutcome outcome = RunBlocking(ctx, slot.Open(connector, "user", "wrong", std::chrono::milliseconds{5000}));

	BOOST_CHECK(outcome.phase == Phase::Authorize);
	BOOST_CHECK_EQUAL(outcome.code, 481);
	BOOST_CHECK_EQUAL(outcome.text, "bad login");
	BOOST_CHECK(!slot.IsOpen());
}

BOOST_AUTO_TEST_CASE(SessionOpener_ReportsGreetingWithoutError)
{
	// 1xx is not a success but carries no network error; the session must still fail.
	ScriptServer server({"100 help text\r\n"});
	asio::io_context ctx;
	FakeConnector connector{server.Endpoint()};

	auto opened = RunBlocking(ctx, OpenSession(connector, "", "", std::chrono::milliseconds{5000}));

	BOOST_REQUIRE(!opened.Ok());
	BOOST_CHECK(opened.client == nullptr);
	BOOST_CHECK(opened.outcome.phase == Phase::Greeting);
	BOOST_CHECK(opened.outcome.error == Error::NntpUnexpectedResponse);
	BOOST_CHECK_EQUAL(opened.outcome.Describe("test server", "news.example.com"),
					  "Connection to test server (news.example.com) failed: 100 help text");
}

BOOST_AUTO_TEST_CASE(SessionOpener_ReportsAuthorizationFailure)
{
	ScriptServer server({"200 ready\r\n", "381 password required\r\n", "481 bad login\r\n"});
	asio::io_context ctx;
	FakeConnector connector{server.Endpoint()};

	auto opened = RunBlocking(ctx, OpenSession(connector, "user", "wrong", std::chrono::milliseconds{5000}));

	BOOST_REQUIRE(!opened.Ok());
	BOOST_CHECK(opened.outcome.phase == Phase::Authorize);
	BOOST_CHECK(opened.outcome.error == Error::NntpAuthRejected);
	BOOST_CHECK_EQUAL(opened.outcome.code, 481);
	BOOST_CHECK_EQUAL(opened.outcome.Describe("test server", "news.example.com"),
					  "Authorization for test server (news.example.com) failed: 481 bad login");
}

BOOST_AUTO_TEST_SUITE_END()
