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

#include <boost/asio/io_context.hpp>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>

#include "daemon/network/EndpointCache.h"
#include "daemon/network/http/HttpClient.h"
#include "daemon/system/SystemInfo.h"

using namespace network;
using namespace network::http;

BOOST_AUTO_TEST_SUITE(SystemTest)

namespace
{

class FakeCache final : public EndpointCache
{
public:
	Awaitable<std::optional<Endpoints>> Find(std::string, uint16_t, IPVersion, Clock::time_point) override
	{
		co_return std::optional<Endpoints>{Endpoints{
			tcp::endpoint{asio::ip::make_address("192.0.2.1"), 80}}};
	}
	Awaitable<void> Store(std::string, uint16_t, IPVersion, Endpoints, Clock::time_point) override
	{
		co_return;
	}
	Awaitable<void> Invalidate(std::string, uint16_t, IPVersion) override { co_return; }
};

class FakeTransport final : public Transport
{
public:
	explicit FakeTransport(std::string reply) { reads.push_back(std::move(reply)); }

	Awaitable<Result<size_t>> Read(MutableBuffer buffer) override
	{
		if (reads.empty())
		{
			co_return Error::ConnectionLost;
		}
		std::string data = std::move(reads.front());
		reads.pop_front();
		const size_t size = std::min(data.size(), buffer.size());
		if (size > 0)
		{
			std::memcpy(buffer.data(), data.data(), size);
		}
		co_return size;
	}
	Awaitable<Result<void>> Send(ConstBuffer buffer) override
	{
		request.append(static_cast<const char*>(buffer.data()), buffer.size());
		co_return Result<void>{};
	}
	void SetReadCap(std::optional<std::chrono::steady_clock::time_point>) override {}
	Awaitable<Result<void>> Close() override { co_return Result<void>{}; }
	tcp::endpoint LocalEndpoint() override
	{
		return tcp::endpoint{asio::ip::make_address("127.0.0.1"), 50000};
	}
	void Cancel() noexcept override {}

	std::string request;

private:
	std::deque<std::string> reads;
};

std::string Reply(const std::string& status, const std::string& body)
{
	return "HTTP/1.1 " + status + "\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
}

struct Fixture
{
	asio::io_context ctx;
	asio::executor_work_guard<asio::io_context::executor_type> work{asio::make_work_guard(ctx)};
	std::shared_ptr<FakeCache> cache{std::make_shared<FakeCache>()};
	std::shared_ptr<FakeTransport> transport;
	std::shared_ptr<HttpClient> client;
	std::thread runner;

	explicit Fixture(std::string reply)
	{
		transport = std::make_shared<FakeTransport>(std::move(reply));
		Dialer dialer = [transport = transport](Executor, Endpoints endpoints, Options,
			std::shared_ptr<ssl::context>) -> Awaitable<Result<DialedTransport>>
		{
			co_return DialedTransport{transport,
				endpoints.empty() ? tcp::endpoint{} : endpoints.front()};
		};
		client = std::make_shared<HttpClient>(ctx.get_executor(), nullptr, cache, HttpOptions{},
			std::move(dialer));
		runner = std::thread{[this] { ctx.run(); }};
	}

	~Fixture()
	{
		work.reset();
		ctx.stop();
		runner.join();
	}
};

}

BOOST_AUTO_TEST_CASE(NetworkInfo_FetchReturnsTrimmedBodyAndLocalAddress)
{
	Fixture fixture{Reply("200 OK", " 203.0.113.7\n")};

	const auto network = System::FetchNetworkInfo(*fixture.client, "http://example.test/");

	BOOST_CHECK_EQUAL(network.publicIP, "203.0.113.7");
	BOOST_CHECK_EQUAL(network.privateIP, "127.0.0.1");
	BOOST_CHECK(fixture.transport->request.starts_with("GET / HTTP/1.1\r\n"));
}

BOOST_AUTO_TEST_CASE(NetworkInfo_FetchNon200ReturnsEmpty)
{
	Fixture fixture{Reply("404 Not Found", "no")};

	const auto network = System::FetchNetworkInfo(*fixture.client, "http://example.test/");

	BOOST_CHECK(network.publicIP.empty());
	BOOST_CHECK(network.privateIP.empty());
}

BOOST_AUTO_TEST_SUITE_END()
