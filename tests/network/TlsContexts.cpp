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

#include <atomic>
#include <future>
#include <thread>

#include "daemon/async/ExecutorPool.h"
#include "daemon/network/TlsContexts.h"

#include <openssl/ssl.h>

using namespace network;

namespace
{

constexpr const char* CIPHER_A = "ECDHE-RSA-AES128-GCM-SHA256";
constexpr const char* CIPHER_B = "ECDHE-RSA-AES256-GCM-SHA384";

template <typename A>
auto RunBlocking(asio::io_context& ctx, A&& awaitable)
{
	ctx.restart();
	auto fut = asio::co_spawn(ctx, std::forward<A>(awaitable), asio::use_future);
	ctx.run();
	return fut.get();
}

}

BOOST_AUTO_TEST_SUITE(NetworkTest)

BOOST_AUTO_TEST_CASE(TlsContexts_SameKeyReturnsSameContext)
{
	asio::io_context ctx;
	TlsContexts contexts{{.certCheck = false}, asio::make_strand(ctx.get_executor())};
	auto first = RunBlocking(ctx, contexts.Get(CertVerification::Strict));
	auto second = RunBlocking(ctx, contexts.Get(CertVerification::Strict));
	BOOST_REQUIRE(first.has_value());
	BOOST_REQUIRE(second.has_value());
	BOOST_CHECK(first.value() == second.value());
}

BOOST_AUTO_TEST_CASE(TlsContexts_DifferentCipherReturnsDifferentContext)
{
	asio::io_context ctx;
	TlsContexts contexts{{.certCheck = false}, asio::make_strand(ctx.get_executor())};
	auto a = RunBlocking(ctx, contexts.Get(CertVerification::None, CIPHER_A));
	auto b = RunBlocking(ctx, contexts.Get(CertVerification::None, CIPHER_B));
	BOOST_REQUIRE(a.has_value());
	BOOST_REQUIRE(b.has_value());
	BOOST_CHECK(a.value() != b.value());
}

// A TLS 1.2 cipher alone must be negotiable: TLS 1.3 stays off, or its default suites win on any TLS 1.3 server.
BOOST_AUTO_TEST_CASE(TlsContexts_LegacyCipherDisablesTls13)
{
	asio::io_context ctx;
	TlsContexts contexts{{.certCheck = false}, asio::make_strand(ctx.get_executor())};
	auto result = RunBlocking(ctx, contexts.Get(CertVerification::None, CIPHER_A));
	BOOST_REQUIRE(result.has_value());
	BOOST_CHECK(SSL_CTX_get_options(result.value()->native_handle()) & SSL_OP_NO_TLSv1_3);
}

// A burst of records already in the SSL input buffer is processed in one call instead of one record per call.
BOOST_AUTO_TEST_CASE(TlsContexts_ReadAheadIsEnabled)
{
	asio::io_context ctx;
	TlsContexts contexts{{.certCheck = false}, asio::make_strand(ctx.get_executor())};
	auto result = RunBlocking(ctx, contexts.Get(CertVerification::None));
	BOOST_REQUIRE(result.has_value());
	BOOST_CHECK_EQUAL(SSL_CTX_get_read_ahead(result.value()->native_handle()), 1);
}

BOOST_AUTO_TEST_CASE(TlsContexts_Tls13CipherKeepsTls13)
{
	asio::io_context ctx;
	TlsContexts contexts{{.certCheck = false}, asio::make_strand(ctx.get_executor())};
	auto result = RunBlocking(ctx, contexts.Get(CertVerification::None, "TLS_AES_128_GCM_SHA256"));
	BOOST_REQUIRE(result.has_value());
	BOOST_CHECK(!(SSL_CTX_get_options(result.value()->native_handle()) & SSL_OP_NO_TLSv1_3));
}

BOOST_AUTO_TEST_CASE(TlsContexts_NoneVerificationIgnoresMissingStore)
{
	asio::io_context ctx;
	TlsContexts contexts{{.certStore = "/nonexistent/path/does-not-exist", .certCheck = true}, asio::make_strand(ctx.get_executor())};
	BOOST_CHECK(RunBlocking(ctx, contexts.Get(CertVerification::None)).has_value());
}

BOOST_AUTO_TEST_CASE(TlsContexts_StrictWithoutStoreFails)
{
	asio::io_context ctx;
	TlsContexts contexts{{.certStore = "/nonexistent/path/does-not-exist", .certCheck = true}, asio::make_strand(ctx.get_executor())};
	auto result = RunBlocking(ctx, contexts.Get(CertVerification::Strict));
	BOOST_REQUIRE(!result.has_value());
	BOOST_CHECK(result.error() == Error::TlsVerifyFailed);
}

// A failed cipher must not leave a half-configured context in the cache: the second call builds and fails again.
BOOST_AUTO_TEST_CASE(TlsContexts_InvalidCipherFailsAndIsNotCached)
{
	asio::io_context ctx;
	TlsContexts contexts{{.certCheck = false}, asio::make_strand(ctx.get_executor())};
	for (int call = 0; call < 2; ++call)
	{
		auto result = RunBlocking(ctx, contexts.Get(CertVerification::None, "NOT-A-REAL-CIPHER"));
		BOOST_REQUIRE(!result.has_value());
		BOOST_CHECK(result.error() == Error::LocalFailure);
	}
}

BOOST_AUTO_TEST_CASE(TlsContexts_CertCheckRequiresStore)
{
	asio::io_context ctx;
	TlsContexts contexts{{.certStore = "", .certCheck = true}, asio::make_strand(ctx.get_executor())};
	BOOST_CHECK(!contexts.GetCertStore());
	auto result = RunBlocking(ctx, contexts.Get(CertVerification::Strict));
	BOOST_REQUIRE(!result.has_value());
	BOOST_CHECK(result.error() == Error::TlsVerifyFailed);
}

BOOST_AUTO_TEST_CASE(TlsContexts_CertStoreDirectoryIsLoaded)
{
	const fs::path dir = fs::temp_directory_path() / ("nzbget_tls_store_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
	fs::create_directories(dir);
	asio::io_context ctx;
	TlsContexts contexts{{.certStore = dir, .certCheck = true}, asio::make_strand(ctx.get_executor())};
	BOOST_CHECK(contexts.GetCertStore());
	fs::remove_all(dir);
}

BOOST_AUTO_TEST_CASE(TlsContexts_NoCertCheckHasNoStore)
{
	asio::io_context ctx;
	TlsContexts contexts{{.certCheck = false}, asio::make_strand(ctx.get_executor())};
	BOOST_CHECK(!contexts.GetCertStore());
}

// Callers run on four executors; each key must map to one context, and the cipher must not touch published contexts.
BOOST_AUTO_TEST_CASE(TlsContexts_ConcurrentCallersFromSeveralExecutors)
{
	async::ExecutorPool pool{4};
	TlsContexts contexts{{.certCheck = false}, asio::make_strand(pool.Next())};
	std::atomic<int> finished{0};
	std::atomic<int> wrong{0};

	auto caller = [&contexts, &finished, &wrong]() -> Awaitable<void> {
		for (int i = 0; i < 50; ++i)
		{
			auto a = co_await contexts.Get(CertVerification::None, CIPHER_A);
			auto b = co_await contexts.Get(CertVerification::None, CIPHER_B);
			auto again = co_await contexts.Get(CertVerification::None, CIPHER_A);
			if (!a.has_value() || !b.has_value() || !again.has_value() || a.value() == b.value() || a.value() != again.value())
			{
				wrong.fetch_add(1);
			}
		}
		finished.fetch_add(1);
	};
	for (int id = 0; id < 4; ++id)
	{
		asio::co_spawn(pool.Next(), caller(), asio::detached);
	}

	for (int waited = 0; finished.load() < 4 && waited < 10000; waited += 5)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds{5});
	}
	pool.Stop();
	BOOST_CHECK_EQUAL(finished.load(), 4);
	BOOST_CHECK_EQUAL(wrong.load(), 0);
}

// A call that reached a stopped strand would wait forever; after Close() it must return without touching the strand.
BOOST_AUTO_TEST_CASE(TlsContexts_GetAfterCloseReturnsCanceledWithoutWaitingOnStrand)
{
	asio::io_context stranded(1);
	asio::io_context caller(1);
	auto guard = asio::make_work_guard(caller);
	std::thread runner{[&caller] { caller.run(); }};

	TlsContexts contexts{{.certCheck = false}, asio::make_strand(stranded.get_executor())};
	contexts.Close();
	auto result = asio::co_spawn(caller, contexts.Get(CertVerification::None), asio::use_future);
	const bool ready = result.wait_for(std::chrono::seconds{2}) == std::future_status::ready;

	guard.reset();
	caller.stop();
	runner.join();
	BOOST_REQUIRE(ready);
	auto value = result.get();
	BOOST_REQUIRE(!value.has_value());
	BOOST_CHECK(value.error() == Error::Canceled);
}

BOOST_AUTO_TEST_SUITE_END()
