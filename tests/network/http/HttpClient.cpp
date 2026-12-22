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

#include <boost/asio/cancellation_signal.hpp>
#include <boost/asio/cancellation_type.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/ssl.hpp>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "../TestSupport.h"
#include "daemon/network/EndpointCache.h"
#include "daemon/network/TlsProvider.h"
#include "daemon/network/http/HttpClient.h"

using namespace network;
using namespace network::http;
using namespace std::chrono_literals;

BOOST_AUTO_TEST_SUITE(NetworkTest)

namespace
{

class FakeCache final : public EndpointCache
{
public:
	Awaitable<std::optional<Endpoints>> Find(std::string, uint16_t, IPVersion, Clock::time_point) override
	{
		if (miss)
		{
			co_return std::optional<Endpoints>{};
		}
		co_return std::optional<Endpoints>{empty
			? Endpoints{}
			: Endpoints{tcp::endpoint{asio::ip::make_address("192.0.2.1"), 80}}};
	}

	Awaitable<void> Store(std::string, uint16_t, IPVersion, Endpoints, Clock::time_point) override
	{
		co_return;
	}

	Awaitable<void> Invalidate(std::string, uint16_t, IPVersion) override
	{
		++invalidations;
		co_return;
	}

	bool miss{false};
	bool empty{false};
	int invalidations{0};
};

class FakeTlsProvider final : public TlsProvider
{
public:
	Awaitable<Result<std::shared_ptr<ssl::context>>> Get(CertVerification, std::string) override
	{
		if (error != Error::None)
		{
			co_return error;
		}
		co_return m_context;
	}

	Error error{Error::None};
	std::shared_ptr<ssl::context> m_context{std::make_shared<ssl::context>(ssl::context::tls_client)};
};

struct ReadStep
{
	std::string data;
	Error error{Error::None};
	bool block{false};
};

/// Deterministic byte stream: replays scripted reads and never touches a socket.
class FakeTransport final : public Transport
{
public:
	Awaitable<Result<size_t>> Read(MutableBuffer buffer) override
	{
		if (reads.empty())
		{
			co_return Error::ConnectionLost;
		}
		ReadStep step = std::move(reads.front());
		reads.pop_front();
		if (step.block)
		{
			if (onBlock)
			{
				auto callback = std::move(onBlock);
				onBlock = nullptr;
				callback();
			}
			try
			{
				co_await hold->Wait();
			}
			catch (const boost::system::system_error&)
			{
				co_return Error::Canceled;
			}
		}
		if (step.error != Error::None)
		{
			co_return step.error;
		}
		const size_t size = std::min(step.data.size(), buffer.size());
		if (size > 0)
		{
			std::memcpy(buffer.data(), step.data.data(), size);
		}
		co_return size;
	}

	Awaitable<Result<void>> Send(ConstBuffer buffer) override
	{
		sent.append(static_cast<const char*>(buffer.data()), buffer.size());
		co_return Result<void>{};
	}

	void SetReadCap(std::optional<std::chrono::steady_clock::time_point>) override {}

	Awaitable<Result<void>> Close() override
	{
		closeCalled = true;
		co_return Result<void>{};
	}

	tcp::endpoint LocalEndpoint() override { return tcp::endpoint{asio::ip::make_address("127.0.0.1"), 50000}; }

	void Cancel() noexcept override { cancelCalled = true; }

	std::deque<ReadStep> reads;
	std::shared_ptr<AsyncGate> hold;
	std::function<void()> onBlock;
	std::string sent;
	bool closeCalled{false};
	bool cancelCalled{false};
};

std::shared_ptr<FakeTransport> TransportFor(std::string reply)
{
	auto transport = std::make_shared<FakeTransport>();
	transport->reads.push_back({std::move(reply)});
	return transport;
}

std::string Reply(const std::string& status, const std::string& headers, const std::string& body)
{
	return "HTTP/1.1 " + status + "\r\n" + headers + "\r\n" + body;
}

struct DialStep
{
	Error error{Error::None};
	std::shared_ptr<FakeTransport> transport;
	bool block{false};
};

struct DialerFakes
{
	std::deque<DialStep> steps;
	std::vector<Options> options;
	std::vector<bool> tls;
	int calls{0};
	std::shared_ptr<AsyncGate> hold;
	std::function<void()> onBlock;
};

Dialer MakeDialer(DialerFakes& fakes)
{
	return [&fakes](Executor, Endpoints endpoints, Options options, std::shared_ptr<ssl::context> tls)
		-> Awaitable<Result<DialedTransport>>
	{
		++fakes.calls;
		fakes.options.push_back(options);
		fakes.tls.push_back(tls != nullptr);
		DialStep step;
		if (!fakes.steps.empty())
		{
			step = std::move(fakes.steps.front());
			fakes.steps.pop_front();
		}
		else
		{
			step.transport = std::make_shared<FakeTransport>();
		}
		if (step.block)
		{
			if (fakes.onBlock)
			{
				auto callback = std::move(fakes.onBlock);
				fakes.onBlock = nullptr;
				callback();
			}
			try
			{
				co_await fakes.hold->Wait();
			}
			catch (const boost::system::system_error&)
			{
				co_return Error::Canceled;
			}
		}
		if (step.error != Error::None)
		{
			co_return step.error;
		}
		co_return DialedTransport{std::move(step.transport),
			endpoints.empty() ? tcp::endpoint{} : endpoints.front()};
	};
}

struct Fixture
{
	asio::io_context ctx;
	std::shared_ptr<FakeCache> cache{std::make_shared<FakeCache>()};
	std::shared_ptr<FakeTlsProvider> tls{std::make_shared<FakeTlsProvider>()};
	DialerFakes dial;
	std::shared_ptr<HttpClient> client{std::make_shared<HttpClient>(
		ctx.get_executor(), tls, cache, HttpOptions{}, MakeDialer(dial))};

	Result<HttpResponse> Get(std::string url, std::chrono::milliseconds timeout = 0ms,
		std::shared_ptr<asio::cancellation_signal> signal = nullptr)
	{
		return RunBlocking(ctx, client->Get(std::move(url), timeout, std::move(signal)));
	}
};

}

BOOST_FIXTURE_TEST_CASE(HttpClient_GetSendsRequestAndReturnsResponse, Fixture)
{
	auto transport = TransportFor(Reply("200 OK", "Content-Length: 5\r\nX-Test: yes\r\n", "hello"));
	dial.steps.push_back({Error::None, transport});

	auto response = Get("http://example.test:8080/path?q=1");

	BOOST_REQUIRE(response.has_value());
	BOOST_CHECK_EQUAL(response->head.status, 200u);
	BOOST_CHECK_EQUAL(response->body, "hello");
	BOOST_CHECK_EQUAL(response->localAddress, "127.0.0.1");
	const auto* testHeader = response->head.Header("x-test");
	BOOST_REQUIRE(testHeader);
	BOOST_CHECK_EQUAL(*testHeader, "yes");
	BOOST_CHECK(transport->sent.starts_with("GET /path?q=1 HTTP/1.1\r\n"));
	BOOST_CHECK(transport->sent.find("Host: example.test:8080\r\n") != std::string::npos);
	BOOST_CHECK(transport->sent.find("User-Agent: nzbget\r\n") != std::string::npos);
	BOOST_CHECK(transport->sent.find("Connection: close\r\n") != std::string::npos);
	BOOST_REQUIRE_EQUAL(dial.options.size(), 1u);
	BOOST_CHECK_EQUAL(dial.options[0].host, "example.test");
	BOOST_CHECK(!dial.options[0].verifyHostname);
	BOOST_CHECK(dial.options[0].releaseSslBuffers);
	BOOST_CHECK(transport->cancelCalled);
	BOOST_CHECK(!transport->closeCalled);
}

BOOST_FIXTURE_TEST_CASE(HttpClient_TlsResponseForcesCloseWithoutWaiting, Fixture)
{
	auto transport = TransportFor(Reply("200 OK", "Content-Length: 2\r\n", "ok"));
	dial.steps.push_back({Error::None, transport});

	auto response = Get("https://example.test/");

	BOOST_REQUIRE(response.has_value());
	BOOST_CHECK_EQUAL(response->body, "ok");
	BOOST_CHECK(transport->cancelCalled);
	BOOST_CHECK(!transport->closeCalled);
	BOOST_REQUIRE_EQUAL(dial.options.size(), 1u);
	BOOST_CHECK(dial.options[0].verifyHostname);
	BOOST_CHECK(dial.tls[0]);
}

BOOST_FIXTURE_TEST_CASE(HttpClient_ChunkedBodyDecodesAndDropsTransferEncoding, Fixture)
{
	dial.steps.push_back({Error::None,
		TransportFor(Reply("200 OK", "Transfer-Encoding: chunked\r\n", "3\r\nabc\r\n2\r\nde\r\n0\r\n\r\n"))});

	auto response = Get("http://example.test/");

	BOOST_REQUIRE(response.has_value());
	BOOST_CHECK_EQUAL(response->body, "abcde");
	BOOST_CHECK(!response->head.Header("transfer-encoding"));
}

BOOST_FIXTURE_TEST_CASE(HttpClient_CloseDelimitedBodyEndsWithTheConnection, Fixture)
{
	dial.steps.push_back({Error::None, TransportFor(Reply("200 OK", "", "until close"))});

	auto response = Get("http://example.test/");

	BOOST_REQUIRE(response.has_value());
	BOOST_CHECK_EQUAL(response->body, "until close");
}

BOOST_FIXTURE_TEST_CASE(HttpClient_TruncatedBodyIsAnError, Fixture)
{
	dial.steps.push_back({Error::None,
		TransportFor("HTTP/1.1 200 OK\r\nContent-Length: 100\r\n\r\nabc")});

	auto response = Get("http://example.test/");

	BOOST_REQUIRE(response.has_error());
	BOOST_CHECK(response.error() == Error::ConnectionLost);
}

BOOST_FIXTURE_TEST_CASE(HttpClient_FollowsRelativeRedirect, Fixture)
{
	auto first = TransportFor(Reply("302 Found", "Location: /final\r\nContent-Length: 0\r\n", ""));
	auto second = TransportFor(Reply("200 OK", "Content-Length: 2\r\n", "ok"));
	dial.steps.push_back({Error::None, first});
	dial.steps.push_back({Error::None, second});

	auto response = Get("http://example.test/start");

	BOOST_REQUIRE(response.has_value());
	BOOST_CHECK_EQUAL(response->body, "ok");
	BOOST_REQUIRE_EQUAL(dial.calls, 2);
	BOOST_CHECK(first->sent.starts_with("GET /start HTTP/1.1\r\n"));
	BOOST_CHECK(second->sent.starts_with("GET /final HTTP/1.1\r\n"));
}

BOOST_FIXTURE_TEST_CASE(HttpClient_RedirectLoopIsCapped, Fixture)
{
	const auto loop = Reply("302 Found", "Location: /again\r\nContent-Length: 0\r\n", "");
	for (int i = 0; i < 6; ++i)
	{
		dial.steps.push_back({Error::None, TransportFor(loop)});
	}

	auto response = Get("http://example.test/");

	BOOST_REQUIRE(response.has_error());
	BOOST_CHECK(response.error() == Error::HttpUnexpectedResponse);
	BOOST_CHECK_EQUAL(dial.calls, 6);
}

BOOST_FIXTURE_TEST_CASE(HttpClient_NotFoundIsAResponse, Fixture)
{
	dial.steps.push_back({Error::None, TransportFor(Reply("404 Not Found", "Content-Length: 0\r\n", ""))});

	auto response = Get("http://example.test/");

	BOOST_REQUIRE(response.has_value());
	BOOST_CHECK_EQUAL(response->head.status, 404u);
}

BOOST_FIXTURE_TEST_CASE(HttpClient_RejectsContentEncoding, Fixture)
{
	dial.steps.push_back({Error::None,
		TransportFor(Reply("200 OK", "Content-Encoding: gzip\r\nContent-Length: 0\r\n", ""))});

	auto response = Get("http://example.test/");

	BOOST_REQUIRE(response.has_error());
	BOOST_CHECK(response.error() == Error::HttpUnexpectedResponse);
}

BOOST_FIXTURE_TEST_CASE(HttpClient_RefusesTlsToHttpRedirect, Fixture)
{
	dial.steps.push_back({Error::None,
		TransportFor(Reply("302 Found", "Location: http://example.test/next\r\nContent-Length: 0\r\n", ""))});

	auto response = Get("https://example.test/");

	BOOST_REQUIRE(response.has_error());
	BOOST_CHECK(response.error() == Error::HttpUnexpectedResponse);
	BOOST_REQUIRE_EQUAL(dial.calls, 1);
	BOOST_CHECK(dial.tls[0]);
}

BOOST_FIXTURE_TEST_CASE(HttpClient_InvalidatesCacheOnAddressFailureOnly, Fixture)
{
	dial.steps.push_back({Error::ConnectFailed, nullptr});
	auto failed = Get("http://example.test/");
	BOOST_REQUIRE(failed.has_error());
	BOOST_CHECK(failed.error() == Error::ConnectFailed);
	BOOST_CHECK_EQUAL(cache->invalidations, 1);

	dial.steps.push_back({Error::TlsVerifyFailed, nullptr});
	auto rejected = Get("http://example.test/");
	BOOST_REQUIRE(rejected.has_error());
	BOOST_CHECK(rejected.error() == Error::TlsVerifyFailed);
	BOOST_CHECK_EQUAL(cache->invalidations, 1);
}

BOOST_FIXTURE_TEST_CASE(HttpClient_EmptyCachedEndpointsFailResolution, Fixture)
{
	cache->empty = true;

	auto response = Get("http://example.test/");

	BOOST_REQUIRE(response.has_error());
	BOOST_CHECK(response.error() == Error::ResolveFailed);
	BOOST_CHECK_EQUAL(dial.calls, 0);
}

BOOST_FIXTURE_TEST_CASE(HttpClient_CancelSignalCancelsBlockedRead, Fixture)
{
	auto transport = std::make_shared<FakeTransport>();
	transport->reads.push_back({"", Error::None, true});
	transport->hold = std::make_shared<AsyncGate>(ctx.get_executor());
	auto signal = std::make_shared<asio::cancellation_signal>();
	transport->onBlock = [executor = ctx.get_executor(), signal]
	{
		asio::post(executor, [signal] { signal->emit(asio::cancellation_type::all); });
	};
	dial.steps.push_back({Error::None, transport});

	auto response = Get("http://example.test/", 1s, signal);

	BOOST_REQUIRE(response.has_error());
	BOOST_CHECK(response.error() == Error::Canceled);
}

BOOST_AUTO_TEST_SUITE_END()
