
#include "nzbget.h"

#include <boost/test/unit_test.hpp>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/use_future.hpp>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <functional>
#include <future>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "Async.h"
#include "TestSupport.h"
#include "daemon/network/NetworkComponent.h"

using namespace network;
using namespace std::chrono_literals;

namespace
{

struct ComponentFixture
{
	async::ExecutorPool pool{1};
	NetworkComponent component{NetworkComponent::Config{.certCheck = false}, pool.Next()};
};

/// Deterministic connection: optionally sends one scripted reply, then blocks until cancelled.
class BlockedTransport final : public Transport
{
public:
	BlockedTransport(std::shared_ptr<AsyncGate> hold, std::shared_ptr<Latch> started, std::string first = {})
		: m_hold{std::move(hold)}, m_started{std::move(started)}, m_first{std::move(first)}
	{
	}

	Awaitable<Result<size_t>> Read(MutableBuffer buffer) override
	{
		if (!m_first.empty())
		{
			const size_t size = std::min(m_first.size(), buffer.size());
			std::memcpy(buffer.data(), m_first.data(), size);
			m_first.erase(0, size);
			co_return size;
		}
		if (m_started)
		{
			m_started->CountDown();
		}
		try
		{
			co_await m_hold->Wait();
		}
		catch (const boost::system::system_error&)
		{
			co_return Error::Canceled;
		}
		co_return Error::ConnectionLost;
	}

	Awaitable<Result<void>> Send(ConstBuffer) override { co_return Result<void>{}; }
	void SetReadCap(std::optional<std::chrono::steady_clock::time_point>) override {}
	Awaitable<Result<void>> Close() override { co_return Result<void>{}; }
	tcp::endpoint LocalEndpoint() override { return {}; }
	void Cancel() noexcept override {}

private:
	std::shared_ptr<AsyncGate> m_hold;
	std::shared_ptr<Latch> m_started;
	std::string m_first;
};

http::Dialer FixedDialer(std::shared_ptr<Transport> transport)
{
	return [transport = std::move(transport)](Executor, Endpoints endpoints, Options,
		std::shared_ptr<ssl::context>) -> Awaitable<Result<DialedTransport>>
	{
		co_return DialedTransport{transport, endpoints.empty() ? tcp::endpoint{} : endpoints.front()};
	};
}

std::future<Result<http::HttpResponse>> SpawnGet(Executor executor, std::shared_ptr<http::HttpClient> client,
	std::string url)
{
	return asio::co_spawn(executor, client->Get(std::move(url), std::chrono::milliseconds::zero()),
		asio::use_future);
}

// Awaits `awaitable` on a local context; a call stuck on a stopped executor fails after the watchdog instead of hanging.
template <typename A>
auto Await(A awaitable)
{
	asio::io_context ctx;
	return RunBlocking(ctx, std::move(awaitable), 10s);
}

}

BOOST_AUTO_TEST_SUITE(NetworkTest)

BOOST_AUTO_TEST_CASE(NetworkComponent_HasNetworkIdAndName)
{
	BOOST_CHECK(async::ComponentTraits<NetworkComponent>::Id == async::ComponentId::Network);
	BOOST_CHECK_EQUAL(async::ComponentTraits<NetworkComponent>::Name, "network");
}

BOOST_AUTO_TEST_CASE(NetworkComponent_CertStoreFollowsCertCheck)
{
	TempDir dir;
	async::ExecutorPool pool{1};
	NetworkComponent checked{NetworkComponent::Config{.certStore = dir.Path(), .certCheck = true}, pool.Next()};
	NetworkComponent unchecked{NetworkComponent::Config{.certCheck = false}, pool.Next()};

	BOOST_CHECK(checked.GetCertStore());
	BOOST_CHECK(!unchecked.GetCertStore());
}

BOOST_AUTO_TEST_CASE(NetworkComponent_VendsOneDnsCacheAndTlsContexts)
{
	async::ExecutorPool pool{1};
	NetworkComponent component{NetworkComponent::Config{.certCheck = false}, pool.Next()};

	BOOST_REQUIRE(component.GetDnsCache());
	BOOST_REQUIRE(component.GetTlsContexts());
	BOOST_CHECK(component.GetDnsCache() == component.GetDnsCache());
	BOOST_CHECK(component.GetTlsContexts() == component.GetTlsContexts());
}

BOOST_FIXTURE_TEST_CASE(NetworkComponent_StopReleasesClientAndIsIdempotent, ComponentFixture)
{
	BOOST_REQUIRE(component.GetHttpClient());

	component.Stop();
	component.Stop();

	BOOST_CHECK(!component.GetHttpClient());
}

BOOST_FIXTURE_TEST_CASE(NetworkComponent_StopClosesCachesForLaterCallers, ComponentFixture)
{
	const auto tls = component.GetTlsContexts();
	const auto dns = component.GetDnsCache();
	const auto now = DnsCache::Clock::now();
	const Endpoints endpoints{tcp::endpoint{asio::ip::make_address_v4("127.0.0.1"), 119}};
	Await(dns->Store("news.example", 119, IPVersion::Auto, endpoints, now));
	component.Stop();

	auto context = Await(tls->Get(CertVerification::None));
	BOOST_REQUIRE(!context.has_value());
	BOOST_CHECK(context.error() == Error::Canceled);
	BOOST_CHECK(!Await(dns->Find("news.example", 119, IPVersion::Auto, now)));
}

// The closed gate must hold even when the network pool is already gone: a call must not post to its executor.
BOOST_AUTO_TEST_CASE(NetworkComponent_CachesCloseBeforePoolStops)
{
	async::ExecutorPool pool{1};
	NetworkComponent component{NetworkComponent::Config{.certCheck = false}, pool.Next()};
	const auto tls = component.GetTlsContexts();
	const auto dns = component.GetDnsCache();
	component.Stop();
	pool.Stop();

	auto context = Await(tls->Get(CertVerification::None));
	BOOST_REQUIRE(!context.has_value());
	BOOST_CHECK(context.error() == Error::Canceled);
	BOOST_CHECK(!Await(dns->Find("news.example", 119, IPVersion::Auto, DnsCache::Clock::now())));
}

BOOST_AUTO_TEST_CASE(NetworkComponent_StopCancelsRequestBlockedBeforeResponse)
{
	async::ExecutorPool pool{1};
	auto executor = pool.Next();
	auto hold = std::make_shared<AsyncGate>(executor);
	auto started = std::make_shared<Latch>();
	auto transport = std::make_shared<BlockedTransport>(hold, started);
	NetworkComponent component{NetworkComponent::Config{.certCheck = false}, executor, FixedDialer(transport)};
	auto client = component.GetHttpClient();

	auto result = SpawnGet(executor, client, "http://127.0.0.1/");
	BOOST_REQUIRE(started->WaitFor(5s));

	component.Stop();

	auto response = result.get();
	BOOST_REQUIRE(response.has_error());
	BOOST_CHECK(response.error() == Error::Canceled);
}

BOOST_AUTO_TEST_CASE(NetworkComponent_StopCancelsRequestBlockedMidBody)
{
	async::ExecutorPool pool{1};
	auto executor = pool.Next();
	auto hold = std::make_shared<AsyncGate>(executor);
	auto started = std::make_shared<Latch>();
	auto transport = std::make_shared<BlockedTransport>(hold, started,
		"HTTP/1.1 200 OK\r\nContent-Length: 100\r\n\r\nabc");
	NetworkComponent component{NetworkComponent::Config{.certCheck = false}, executor, FixedDialer(transport)};
	auto client = component.GetHttpClient();

	auto result = SpawnGet(executor, client, "http://127.0.0.1/");
	BOOST_REQUIRE(started->WaitFor(5s));

	component.Stop();

	auto response = result.get();
	BOOST_REQUIRE(response.has_error());
	BOOST_CHECK(response.error() == Error::Canceled);
}

BOOST_AUTO_TEST_CASE(NetworkComponent_StopCancelsRequestBlockedInDial)
{
	async::ExecutorPool pool{1};
	auto executor = pool.Next();
	auto hold = std::make_shared<AsyncGate>(executor);
	auto started = std::make_shared<Latch>();
	http::Dialer dialer = [hold, started](Executor, Endpoints, Options,
		std::shared_ptr<ssl::context>) -> Awaitable<Result<DialedTransport>>
	{
		started->CountDown();
		try
		{
			co_await hold->Wait();
		}
		catch (const boost::system::system_error&)
		{
			co_return Error::Canceled;
		}
		co_return Error::ConnectFailed;
	};
	NetworkComponent component{NetworkComponent::Config{.certCheck = false}, executor, std::move(dialer)};
	auto client = component.GetHttpClient();

	auto result = SpawnGet(executor, client, "https://127.0.0.1/");
	BOOST_REQUIRE(started->WaitFor(5s));

	component.Stop();

	auto response = result.get();
	BOOST_REQUIRE(response.has_error());
	BOOST_CHECK(response.error() == Error::Canceled);
}

BOOST_AUTO_TEST_CASE(NetworkComponent_StopCancelsAllConcurrentRequests)
{
	async::ExecutorPool pool{1};
	auto executor = pool.Next();
	auto hold = std::make_shared<AsyncGate>(executor);
	auto started = std::make_shared<Latch>(2);
	std::vector<std::shared_ptr<Transport>> transports{
		std::make_shared<BlockedTransport>(hold, started),
		std::make_shared<BlockedTransport>(hold, started),
	};
	size_t next = 0;
	http::Dialer dialer = [&transports, &next](Executor, Endpoints endpoints, Options,
		std::shared_ptr<ssl::context>) -> Awaitable<Result<DialedTransport>>
	{
		co_return DialedTransport{transports.at(next++),
			endpoints.empty() ? tcp::endpoint{} : endpoints.front()};
	};
	NetworkComponent component{NetworkComponent::Config{.certCheck = false}, executor, std::move(dialer)};
	auto client = component.GetHttpClient();

	auto first = SpawnGet(executor, client, "http://127.0.0.1/");
	auto second = SpawnGet(executor, client, "http://127.0.0.1/");
	BOOST_REQUIRE(started->WaitFor(5s));

	component.Stop();

	for (auto* result : {&first, &second})
	{
		auto response = result->get();
		BOOST_REQUIRE(response.has_error());
		BOOST_CHECK(response.error() == Error::Canceled);
	}
	BOOST_CHECK_EQUAL(next, 2u);
}

BOOST_AUTO_TEST_CASE(NetworkComponent_RequestAfterStopIsCanceledWithoutDialing)
{
	async::ExecutorPool pool{1};
	auto executor = pool.Next();
	int dials = 0;
	http::Dialer dialer = [&dials](Executor, Endpoints, Options,
		std::shared_ptr<ssl::context>) -> Awaitable<Result<DialedTransport>>
	{
		++dials;
		co_return Error::ConnectFailed;
	};
	NetworkComponent component{NetworkComponent::Config{.certCheck = false}, executor, std::move(dialer)};
	auto client = component.GetHttpClient();
	component.Stop();

	auto result = SpawnGet(executor, client, "http://127.0.0.1/");

	auto response = result.get();
	BOOST_REQUIRE(response.has_error());
	BOOST_CHECK(response.error() == Error::Canceled);
	BOOST_CHECK_EQUAL(dials, 0);
}

BOOST_AUTO_TEST_SUITE_END()
