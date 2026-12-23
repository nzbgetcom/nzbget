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

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "daemon/network/Transport.h"
#include "daemon/network/nntp/LeaseRegistry.h"
#include "daemon/network/nntp/ServerChecker.h"

BOOST_AUTO_TEST_SUITE(NetworkTest)

using namespace network;
using namespace network::nntp;
using namespace std::chrono_literals;

namespace
{

class ScriptTransport final : public Transport
{
public:
	explicit ScriptTransport(std::string input) : m_input(std::move(input)) {}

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

	void SetReadCap(std::optional<std::chrono::steady_clock::time_point>) override {}
	Awaitable<Result<void>> Close() override { co_return Result<void>{}; }
	tcp::endpoint LocalEndpoint() override { return tcp::endpoint{}; }
	void Cancel() noexcept override {}

	const std::string& Sent() const noexcept { return m_sent; }

private:
	std::string m_input;
	size_t m_position{0};
	std::string m_sent;
};

class ScriptConnector final : public Connector
{
public:
	explicit ScriptConnector(std::shared_ptr<Transport> transport) : m_transport(std::move(transport)) {}

	Awaitable<Result<std::shared_ptr<Transport>>> Connect() override { co_return m_transport; }

private:
	std::shared_ptr<Transport> m_transport;
};

class ScriptFactory final : public ConnectorFactory
{
public:
	explicit ScriptFactory(std::string input) : m_input(std::move(input)) {}

	Result<std::unique_ptr<Connector>> Make(const ServerCheck&, Executor) override
	{
		auto transport = std::make_shared<ScriptTransport>(m_input);
		transports.push_back(transport);
		return std::unique_ptr<Connector>(std::make_unique<ScriptConnector>(std::move(transport)));
	}

	std::vector<std::shared_ptr<ScriptTransport>> transports;

private:
	std::string m_input;
};

struct Fixture
{
	explicit Fixture(std::string input)
	{
		auto owned = std::make_unique<ScriptFactory>(std::move(input));
		factory = owned.get();
		connectors = std::move(owned);
	}

	SessionOutcome Check()
	{
		ServerChecker checker(executors, connectors, mutex, stopped, running);
		ServerCheck server;
		server.name = "test";
		server.host = "test";
		server.port = 119;
		server.timeout = 2s;
		return checker.Check(server);
	}

	async::ExecutorPool executors{1};
	std::mutex mutex;
	std::atomic<bool> stopped{false};
	LeaseRegistry running;
	std::unique_ptr<ConnectorFactory> connectors;
	ScriptFactory* factory{nullptr};
};

} // namespace

BOOST_AUTO_TEST_CASE(ServerChecker_ProbeAccepts451ForMissingArticle)
{
	Fixture fixture("200 ready\r\n451 article removed\r\n");
	const SessionOutcome outcome = fixture.Check();

	BOOST_CHECK(outcome.Ok());
	BOOST_REQUIRE_EQUAL(fixture.factory->transports.size(), 1u);
	const std::string& sent = fixture.factory->transports[0]->Sent();
	BOOST_CHECK(sent.starts_with("BODY <nzbget-check-"));
	BOOST_CHECK_EQUAL(sent.find("ARTICLE"), std::string::npos);
}

BOOST_AUTO_TEST_CASE(ServerChecker_ProbeFallsBackToArticleWhenBodyRejected)
{
	for (const std::string answer : {"220 0 <x>\r\n", "430 no such article\r\n", "451 article removed\r\n"})
	{
		Fixture fixture("200 ready\r\n500 command not recognized\r\n" + answer);
		const SessionOutcome outcome = fixture.Check();

		BOOST_CHECK(outcome.Ok());
		BOOST_REQUIRE_EQUAL(fixture.factory->transports.size(), 1u);
		const std::string& sent = fixture.factory->transports[0]->Sent();
		BOOST_CHECK(sent.starts_with("BODY <nzbget-check-"));
		BOOST_CHECK(sent.find("\r\nARTICLE <nzbget-check-") != std::string::npos);
	}
}

BOOST_AUTO_TEST_SUITE_END()
