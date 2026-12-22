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
#include <boost/asio/ssl.hpp>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <chrono>
#include <future>
#include <memory>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "TestSupport.h"
#include "daemon/network/TcpTransport.h"
#include "daemon/network/TlsTransport.h"

using namespace network;
using namespace std::chrono_literals;

BOOST_AUTO_TEST_SUITE(NetworkTest)

namespace
{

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

/// Connects a raw TcpTransport and releases its connected socket for the TLS layer.
/// Reports a server-side result and opens @p gate once the server coroutine reached that point.
struct ServerCompletion
{
	explicit ServerCompletion(Executor executor) : gate{executor} {}

	Awaitable<void> Wait() { co_await gate.Wait(); }
	void Open(bool success)
	{
		ok = success;
		gate.Open();
	}

	AsyncGate gate;
	bool ok{false};
};

/// Closes a transport, then gets cancelled: the next await must still throw.
Awaitable<bool> CloseThenAwaitAfterCancel(TlsTransport& transport, asio::cancellation_signal& signal)
{
	co_await transport.Close();

	asio::steady_timer timer(co_await asio::this_coro::executor, std::chrono::steady_clock::time_point::max());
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

// Cancel() on a non-owned object only sets the flag and must not throw; Handshake still returns Canceled.
BOOST_AUTO_TEST_CASE(TlsTransport_CancelWithoutSharedOwnerDoesNotTerminate)
{
	asio::io_context ctx;
	TlsTransport transport(ctx.get_executor(), TestOptions(), MakeClientContext(),
		tcp::socket(ctx.get_executor()));
	BOOST_CHECK(transport.GetState() == TlsTransport::State::Connecting);
	transport.Cancel();

	auto result = RunBlocking(ctx, transport.Handshake());
	BOOST_REQUIRE(!result);
	BOOST_CHECK(result.error() == Error::Canceled);
}

BOOST_AUTO_TEST_CASE(TlsTransport_CloseKeepsCancellationForCaller)
{
	asio::io_context ctx;
	TlsTransport transport(ctx.get_executor(), TestOptions(), MakeClientContext(),
		tcp::socket(ctx.get_executor()));
	asio::cancellation_signal signal;

	BOOST_CHECK(RunBlocking(ctx, CloseThenAwaitAfterCancel(transport, signal)));
}

BOOST_AUTO_TEST_SUITE_END()
