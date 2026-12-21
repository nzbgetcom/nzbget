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

#include <boost/asio/bind_cancellation_slot.hpp>
#include <boost/asio/cancellation_signal.hpp>
#include <boost/asio/cancellation_type.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/this_coro.hpp>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <map>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "TestSupport.h"
#include "daemon/network/Dial.h"
#include "daemon/network/StreamConnector.h"
#include "daemon/network/TcpTransport.h"

using namespace network;
using namespace std::chrono_literals;

BOOST_AUTO_TEST_SUITE(NetworkTest)

namespace
{

class FakeTransport final : public Transport
{
public:
	Awaitable<Result<size_t>> Read(MutableBuffer) override { co_return Error::InvalidState; }
	Awaitable<Result<void>> Send(ConstBuffer) override { co_return Result<void>{}; }
	void SetReadCap(std::optional<std::chrono::steady_clock::time_point>) override {}
	Awaitable<Result<void>> Close() override { co_return Result<void>{}; }
	tcp::endpoint LocalEndpoint() override { return {}; }
	void Cancel() noexcept override {}
};

struct FakeEndpoint
{
	std::chrono::milliseconds latency{0};
	Error error{Error::None};
	std::shared_ptr<AsyncGate> started;
	std::shared_ptr<AsyncGate> pending;
};

struct FakeLog
{
	std::vector<uint16_t> started;
	std::vector<uint16_t> succeeded;
};

/// Simulated connect: signals @p started, waits for @p pending, delays @p latency, then returns @p error or succeeds.
Awaitable<Result<std::shared_ptr<Transport>>> FakeConnect(Executor executor, tcp::endpoint endpoint,
	const std::map<uint16_t, FakeEndpoint>& behavior, FakeLog& log)
{
	log.started.push_back(endpoint.port());
	const auto& fake = behavior.at(endpoint.port());

	if (fake.started)
	{
		fake.started->Open();
	}
	if (fake.pending)
	{
		co_await fake.pending->Wait();
	}
	if (fake.latency > std::chrono::milliseconds::zero())
	{
		SteadyTimer timer(executor);
		timer.expires_after(fake.latency);
		auto [ec] = co_await timer.async_wait(asio::as_tuple(asio::use_awaitable));
		if (ec)
		{
			co_return Error::Canceled;
		}
	}
	if (fake.error != Error::None)
	{
		co_return fake.error;
	}

	log.succeeded.push_back(endpoint.port());
	co_return std::shared_ptr<Transport>(std::make_shared<FakeTransport>());
}

Result<DialedTransport> Race(asio::io_context& ctx, Endpoints endpoints,
	const std::map<uint16_t, FakeEndpoint>& behavior, FakeLog& log,
	std::chrono::milliseconds attemptDelay = ATTEMPT_DELAY,
	std::chrono::steady_clock::duration timeout = std::chrono::seconds{60})
{
	return RunBlocking(ctx, detail::DialUsing(ctx.get_executor(), std::move(endpoints),
		[&behavior, &log](Executor executor, tcp::endpoint endpoint)
		{
			return FakeConnect(executor, endpoint, behavior, log);
		}, attemptDelay), timeout);
}

// Self-signed, valid ~100 years; CN/SAN localhost + 127.0.0.1.
constexpr const char* TEST_CERT = R"PEM(-----BEGIN CERTIFICATE-----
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

std::shared_ptr<ssl::context> MakeClientContext(bool verify = false, bool acceptFailedVerify = false)
{
	auto sslCtx = std::make_shared<ssl::context>(ssl::context::tls_client);
	if (verify)
	{
		sslCtx->set_verify_mode(ssl::verify_peer);
		ErrorCode ec;
		sslCtx->add_certificate_authority(asio::buffer(std::string_view(TEST_CERT)), ec);
		BOOST_REQUIRE(!ec);
		if (acceptFailedVerify)
		{
			// Let the handshake finish so the transport's post-handshake verify-result check is exercised.
			SSL_CTX_set_verify(sslCtx->native_handle(), SSL_VERIFY_PEER,
				[](int, X509_STORE_CTX*) { return 1; });
		}
	}
	return sslCtx;
}

/// Waits @p delay before connecting @p delayedEndpoint; other endpoints connect at once.
class DelayedConnector final : public StreamConnector
{
public:
	DelayedConnector(tcp::endpoint delayedEndpoint, std::chrono::milliseconds delay)
		: m_delayedEndpoint(delayedEndpoint), m_delay(delay)
	{
	}

	Awaitable<Result<std::shared_ptr<Transport>>> Connect(Executor executor, tcp::endpoint endpoint,
		Options options) override
	{
		if (endpoint == m_delayedEndpoint)
		{
			SteadyTimer timer(executor);
			timer.expires_after(m_delay);
			auto [ec] = co_await timer.async_wait(asio::as_tuple(asio::use_awaitable));
			if (ec)
			{
				co_return Error::Canceled;
			}
		}
		auto tcp = std::make_shared<TcpTransport>(executor, options);
		auto connected = co_await tcp->Connect(endpoint);
		if (connected.has_error())
		{
			co_return connected.error();
		}
		co_return std::shared_ptr<Transport>(std::move(tcp));
	}

private:
	tcp::endpoint m_delayedEndpoint;
	std::chrono::milliseconds m_delay;
};

struct NonSocketCounters
{
	int connects{0};
	int transportCalls{0};
	int destructed{0};
};

class NonSocketTransport final : public Transport
{
public:
	explicit NonSocketTransport(NonSocketCounters& counters) : m_counters(counters) {}
	~NonSocketTransport() override { ++m_counters.destructed; }

	Awaitable<Result<size_t>> Read(MutableBuffer) override
	{
		++m_counters.transportCalls;
		co_return Error::InvalidState;
	}
	Awaitable<Result<void>> Send(ConstBuffer) override
	{
		++m_counters.transportCalls;
		co_return Result<void>{};
	}
	void SetReadCap(std::optional<std::chrono::steady_clock::time_point>) override { ++m_counters.transportCalls; }
	Awaitable<Result<void>> Close() override
	{
		++m_counters.transportCalls;
		co_return Result<void>{};
	}
	tcp::endpoint LocalEndpoint() override
	{
		++m_counters.transportCalls;
		return {};
	}
	void Cancel() noexcept override { ++m_counters.transportCalls; }

private:
	NonSocketCounters& m_counters;
};

class NonSocketConnector final : public StreamConnector
{
public:
	explicit NonSocketConnector(NonSocketCounters& counters) : m_counters(counters) {}

	Awaitable<Result<std::shared_ptr<Transport>>> Connect(Executor, tcp::endpoint, Options) override
	{
		++m_counters.connects;
		co_return std::shared_ptr<Transport>(std::make_shared<NonSocketTransport>(m_counters));
	}

private:
	NonSocketCounters& m_counters;
};

}

BOOST_AUTO_TEST_CASE(Dial_NoEndpoints_ReturnsConnectFailed)
{
	asio::io_context ctx;

	auto result = RunBlocking(ctx, Dial(ctx.get_executor(), {}, TestOptions(), nullptr));
	BOOST_REQUIRE(result.has_error());
	BOOST_CHECK(result.error() == Error::ConnectFailed);
}

BOOST_AUTO_TEST_CASE(Dial_SlowFirstEndpoint_SecondWinsAndFirstIsCancelled)
{
	asio::io_context ctx;
	auto firstPending = std::make_shared<AsyncGate>(ctx.get_executor());
	std::map<uint16_t, FakeEndpoint> behavior{
		{1001, {0ms, Error::None, nullptr, firstPending}},
		{1002, {0ms, Error::None}}};
	FakeLog log;

	auto result = Race(ctx, {Loopback(1001), Loopback(1002)}, behavior, log, 30ms);

	BOOST_REQUIRE(result.has_value());
	BOOST_CHECK(log.succeeded == std::vector<uint16_t>{1002});
	BOOST_CHECK(result.value().endpoint == Loopback(1002));
}

BOOST_AUTO_TEST_CASE(Dial_FastFirstEndpoint_SecondIsNeverStarted)
{
	asio::io_context ctx;
	std::map<uint16_t, FakeEndpoint> behavior{{1001, {0ms, Error::None}}, {1002, {0ms, Error::None}}};
	FakeLog log;

	auto result = Race(ctx, {Loopback(1001), Loopback(1002)}, behavior, log);

	BOOST_REQUIRE(result.has_value());
	BOOST_CHECK(log.started == std::vector<uint16_t>{1001});
	BOOST_CHECK(result.value().endpoint == Loopback(1001));
}

BOOST_AUTO_TEST_CASE(Dial_FailedFirstEndpoint_SecondIsUsed)
{
	asio::io_context ctx;
	std::map<uint16_t, FakeEndpoint> behavior{{1001, {0ms, Error::ConnectFailed}}, {1002, {0ms, Error::None}}};
	FakeLog log;

	auto result = Race(ctx, {Loopback(1001), Loopback(1002)}, behavior, log);

	BOOST_REQUIRE(result.has_value());
	BOOST_CHECK(log.succeeded == std::vector<uint16_t>{1002});
	BOOST_CHECK(result.value().endpoint == Loopback(1002));
}

// RFC 8305 §5: a failed attempt starts the next one at once instead of waiting out the stagger.
BOOST_AUTO_TEST_CASE(Dial_FailedFirstEndpoint_SecondStartsAtOnce)
{
	asio::io_context ctx;
	std::map<uint16_t, FakeEndpoint> behavior{{1001, {0ms, Error::ConnectFailed}}, {1002, {0ms, Error::None}}};
	FakeLog log;

	auto result = Race(ctx, {Loopback(1001), Loopback(1002)}, behavior, log, 10s, 2s);

	BOOST_REQUIRE(result.has_value());
}

// The stagger holds while the first attempt is pending: the next one must not start right away.
Awaitable<void> WatchSecondStarted(std::shared_ptr<AsyncGate> firstStarted, const FakeLog& log, bool& secondStartedAtOnce)
{
	co_await firstStarted->Wait();
	secondStartedAtOnce = log.started.size() > 1;
}

BOOST_AUTO_TEST_CASE(Dial_PendingFirstEndpoint_SecondStartsAfterStagger)
{
	asio::io_context ctx;
	auto firstStarted = std::make_shared<AsyncGate>(ctx.get_executor());
	auto firstPending = std::make_shared<AsyncGate>(ctx.get_executor());
	std::map<uint16_t, FakeEndpoint> behavior{
		{1001, {0ms, Error::None, firstStarted, firstPending}},
		{1002, {0ms, Error::None}}};
	FakeLog log;
	bool secondStartedAtOnce = true;
	asio::co_spawn(ctx, WatchSecondStarted(firstStarted, log, secondStartedAtOnce), asio::detached);

	auto result = Race(ctx, {Loopback(1001), Loopback(1002)}, behavior, log, 30ms, 5s);

	BOOST_REQUIRE(result.has_value());
	BOOST_CHECK(!secondStartedAtOnce);
	BOOST_CHECK(log.started == (std::vector<uint16_t>{1001, 1002}));
	BOOST_CHECK(log.succeeded == std::vector<uint16_t>{1002});
}

// The failure of a started middle attempt releases the third one ahead of its stagger slot.
BOOST_AUTO_TEST_CASE(Dial_FailedMiddleEndpoint_ThirdStartsAtOnce)
{
	asio::io_context ctx;
	std::map<uint16_t, FakeEndpoint> behavior{{1001, {0ms, Error::ConnectFailed}}, {1002, {0ms, Error::ConnectFailed}},
		{1003, {0ms, Error::None}}};
	FakeLog log;

	auto result = Race(ctx, {Loopback(1001), Loopback(1002), Loopback(1003)}, behavior, log, 10s, 2s);

	BOOST_REQUIRE(result.has_value());
	BOOST_CHECK(log.started == (std::vector<uint16_t>{1001, 1002, 1003}));
	BOOST_CHECK(log.succeeded == std::vector<uint16_t>{1003});
}

// Zero delay starts every endpoint at once instead of waiting for the first stagger.
BOOST_AUTO_TEST_CASE(Dial_ZeroAttemptDelay_StartsAllEndpointsAtOnce)
{
	asio::io_context ctx;
	auto firstPending = std::make_shared<AsyncGate>(ctx.get_executor());
	std::map<uint16_t, FakeEndpoint> behavior{
		{1001, {0ms, Error::None, nullptr, firstPending}},
		{1002, {0ms, Error::None}}};
	FakeLog log;

	auto result = Race(ctx, {Loopback(1001), Loopback(1002)}, behavior, log, 0ms, 2s);

	BOOST_REQUIRE(result.has_value());
	BOOST_CHECK(log.started == (std::vector<uint16_t>{1001, 1002}));
	BOOST_CHECK(result.value().endpoint == Loopback(1002));
}

// The winner cancels the started loser; that cancel must not release the attempt still waiting for its stagger.
BOOST_AUTO_TEST_CASE(Dial_CancelledLoserDoesNotReleaseWaitingAttempt)
{
	asio::io_context ctx;
	auto secondStarted = std::make_shared<AsyncGate>(ctx.get_executor());
	auto secondPending = std::make_shared<AsyncGate>(ctx.get_executor());
	std::map<uint16_t, FakeEndpoint> behavior{
		{1001, {0ms, Error::None, nullptr, secondStarted}},
		{1002, {0ms, Error::None, secondStarted, secondPending}},
		{1003, {0ms, Error::None}}};
	FakeLog log;

	auto result = Race(ctx, {Loopback(1001), Loopback(1002), Loopback(1003)}, behavior, log, 100ms, 5s);

	BOOST_REQUIRE(result.has_value());
	BOOST_CHECK(log.started == (std::vector<uint16_t>{1001, 1002}));
	BOOST_CHECK(log.succeeded == std::vector<uint16_t>{1001});
}

BOOST_AUTO_TEST_CASE(Dial_TlsFailureIsReportedWhenNothingConnects)
{
	asio::io_context ctx;
	std::map<uint16_t, FakeEndpoint> behavior{{1001, {0ms, Error::TlsVerifyFailed}}, {1002, {0ms, Error::ConnectFailed}}};
	FakeLog log;

	auto result = Race(ctx, {Loopback(1001), Loopback(1002)}, behavior, log);

	BOOST_REQUIRE(result.has_error());
	BOOST_CHECK(result.error() == Error::TlsVerifyFailed);
}

BOOST_AUTO_TEST_CASE(Dial_ChooseError_TlsErrorsBeatCanceledTimeoutAndConnectFailed)
{
	{
		asio::io_context ctx;
		std::map<uint16_t, FakeEndpoint> behavior{{1001, {0ms, Error::TlsVerifyFailed}}, {1002, {0ms, Error::Canceled}}};
		FakeLog log;
		auto result = Race(ctx, {Loopback(1001), Loopback(1002)}, behavior, log);
		BOOST_REQUIRE(result.has_error());
		BOOST_CHECK(result.error() == Error::TlsVerifyFailed);
	}
	{
		asio::io_context ctx;
		std::map<uint16_t, FakeEndpoint> behavior{{1001, {0ms, Error::Timeout}}, {1002, {0ms, Error::TlsHandshakeFailed}}};
		FakeLog log;
		auto result = Race(ctx, {Loopback(1001), Loopback(1002)}, behavior, log);
		BOOST_REQUIRE(result.has_error());
		BOOST_CHECK(result.error() == Error::TlsHandshakeFailed);
	}
}

BOOST_AUTO_TEST_CASE(Dial_ChooseError_CanceledAndTimeoutBeatConnectFailed)
{
	{
		asio::io_context ctx;
		std::map<uint16_t, FakeEndpoint> behavior{{1001, {0ms, Error::ConnectFailed}}, {1002, {0ms, Error::Canceled}}};
		FakeLog log;
		auto result = Race(ctx, {Loopback(1001), Loopback(1002)}, behavior, log);
		BOOST_REQUIRE(result.has_error());
		BOOST_CHECK(result.error() == Error::Canceled);
	}
	{
		asio::io_context ctx;
		std::map<uint16_t, FakeEndpoint> behavior{{1001, {0ms, Error::ConnectFailed}}, {1002, {0ms, Error::Timeout}}};
		FakeLog log;
		auto result = Race(ctx, {Loopback(1001), Loopback(1002)}, behavior, log);
		BOOST_REQUIRE(result.has_error());
		BOOST_CHECK(result.error() == Error::Timeout);
	}
}

BOOST_AUTO_TEST_CASE(Dial_CancelDuringStagger_ReturnsCanceled)
{
	asio::io_context ctx;
	auto started = std::make_shared<AsyncGate>(ctx.get_executor());
	auto firstPending = std::make_shared<AsyncGate>(ctx.get_executor());
	std::map<uint16_t, FakeEndpoint> behavior{
		{1001, {0ms, Error::None, started, firstPending}},
		{1002, {0ms, Error::None}}};
	FakeLog log;
	auto signal = std::make_shared<asio::cancellation_signal>();
	asio::co_spawn(ctx, CancelWhenOpen(started, signal), asio::detached);

	auto result = RunBlocking(ctx, detail::DialUsing(ctx.get_executor(),
		Endpoints{Loopback(1001), Loopback(1002)},
		[&behavior, &log](Executor executor, tcp::endpoint endpoint)
		{
			return FakeConnect(executor, endpoint, behavior, log);
		}, 10s), signal->slot(), 5s);

	BOOST_REQUIRE(result.has_error());
	BOOST_CHECK(result.error() == Error::Canceled);
	BOOST_CHECK(log.started == std::vector<uint16_t>{1001});
	BOOST_CHECK(log.succeeded.empty());
}

BOOST_AUTO_TEST_CASE(Dial_CancelDuringConnect_ReturnsCanceled)
{
	asio::io_context ctx;
	auto started = std::make_shared<AsyncGate>(ctx.get_executor());
	auto pending = std::make_shared<AsyncGate>(ctx.get_executor());
	std::map<uint16_t, FakeEndpoint> behavior{{1001, {0ms, Error::None, started, pending}}};
	FakeLog log;
	auto signal = std::make_shared<asio::cancellation_signal>();
	asio::co_spawn(ctx, CancelWhenOpen(started, signal), asio::detached);

	auto result = RunBlocking(ctx, detail::DialUsing(ctx.get_executor(),
		Endpoints{Loopback(1001)},
		[&behavior, &log](Executor executor, tcp::endpoint endpoint)
		{
			return FakeConnect(executor, endpoint, behavior, log);
		}), signal->slot(), 5s);

	BOOST_REQUIRE(result.has_error());
	BOOST_CHECK(result.error() == Error::Canceled);
	BOOST_CHECK(log.started == std::vector<uint16_t>{1001});
	BOOST_CHECK(log.succeeded.empty());
}

BOOST_AUTO_TEST_CASE(Dial_AllFakeEndpointsFail_ReturnsConnectFailed)
{
	asio::io_context ctx;
	std::map<uint16_t, FakeEndpoint> behavior{{1001, {0ms, Error::ConnectFailed}}, {1002, {0ms, Error::ConnectFailed}}};
	FakeLog log;

	auto result = Race(ctx, {Loopback(1001), Loopback(1002)}, behavior, log);

	BOOST_REQUIRE(result.has_error());
	BOOST_CHECK(result.error() == Error::ConnectFailed);
}

BOOST_AUTO_TEST_CASE(Dial_ChooseErrorRankingAndClassification)
{
	const auto e = [](auto&& exception) { return std::make_exception_ptr(exception); };

	BOOST_CHECK(detail::ChooseError({}) == Error::ConnectFailed);
	BOOST_CHECK(detail::ChooseError({nullptr}) == Error::ConnectFailed);
	BOOST_CHECK(detail::ChooseError({e(Error::TlsVerifyFailed), e(Error::Canceled)}) == Error::TlsVerifyFailed);
	BOOST_CHECK(detail::ChooseError({e(Error::Canceled), e(Error::TlsHandshakeFailed)}) == Error::TlsHandshakeFailed);
	BOOST_CHECK(detail::ChooseError({e(Error::Timeout), e(Error::ServerNameFailed)}) == Error::ServerNameFailed);
	BOOST_CHECK(detail::ChooseError({e(std::runtime_error{"x"}), e(Error::Canceled)}) == Error::LocalFailure);
	BOOST_CHECK(detail::ChooseError({e(Error::Timeout), e(Error::Canceled)}) == Error::Canceled);
	BOOST_CHECK(detail::ChooseError({e(Error::ResourceExhausted), e(Error::Timeout)}) == Error::Timeout);
	BOOST_CHECK(detail::ChooseError({e(Error::ConnectFailed), e(Error::ResourceExhausted)}) == Error::ResourceExhausted);
	BOOST_CHECK(detail::ChooseError({e(boost::system::system_error{asio::error::operation_aborted}),
		e(Error::Timeout)}) == Error::Canceled);
	BOOST_CHECK(detail::ChooseError({e(boost::system::system_error{asio::error::no_memory}),
		e(Error::ConnectFailed)}) == Error::ResourceExhausted);
	BOOST_CHECK(detail::ChooseError({e(std::bad_alloc{}), e(Error::Timeout)}) == Error::Timeout);
	BOOST_CHECK(detail::ChooseError({e(std::bad_alloc{}), e(Error::ConnectFailed)}) == Error::ResourceExhausted);
}

BOOST_AUTO_TEST_CASE(Dial_NonReleasableTransportWithTlsReturnsConnectFailed)
{
	asio::io_context ctx;
	NonSocketCounters counters;
	NonSocketConnector connector(counters);
	auto tls = MakeClientContext();

	auto result = RunBlocking(ctx, Dial(ctx.get_executor(), {Loopback(1001)}, connector, TestOptions(), tls));

	BOOST_REQUIRE(result.has_error());
	BOOST_CHECK(result.error() == Error::ConnectFailed);
	BOOST_CHECK_EQUAL(counters.connects, 1);
	BOOST_CHECK_EQUAL(counters.transportCalls, 0);
	BOOST_CHECK_EQUAL(counters.destructed, 1);
}

BOOST_AUTO_TEST_SUITE_END()
