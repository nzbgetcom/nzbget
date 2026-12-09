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
#include "daemon/network/DnsCache.h"

using namespace network;

namespace
{

using Clock = DnsCache::Clock;

Endpoints OneEndpoint(uint16_t port)
{
	return { tcp::endpoint{boost::asio::ip::make_address_v4("127.0.0.1"), port} };
}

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

BOOST_AUTO_TEST_CASE(DnsCache_HitWithinTtl)
{
	asio::io_context ctx;
	DnsCache cache(asio::make_strand(ctx.get_executor()));
	auto now = Clock::now();
	RunBlocking(ctx, cache.Store("news.example", 119, IPVersion::Auto, OneEndpoint(119), now));
	auto found = RunBlocking(ctx, cache.Find("news.example", 119, IPVersion::Auto, now + std::chrono::seconds{59}));
	BOOST_REQUIRE(found.has_value());
	BOOST_CHECK_EQUAL(found->size(), 1u);
}

BOOST_AUTO_TEST_CASE(DnsCache_PositiveEntryExpiresAfterTtl)
{
	asio::io_context ctx;
	DnsCache cache(asio::make_strand(ctx.get_executor()));
	auto now = Clock::now();
	RunBlocking(ctx, cache.Store("news.example", 119, IPVersion::Auto, OneEndpoint(119), now));
	BOOST_CHECK(!RunBlocking(ctx, cache.Find("news.example", 119, IPVersion::Auto, now + DnsCache::POSITIVE_TTL)));
}

BOOST_AUTO_TEST_CASE(DnsCache_NegativeEntryExpiresAfterFiveSeconds)
{
	asio::io_context ctx;
	DnsCache cache(asio::make_strand(ctx.get_executor()));
	auto now = Clock::now();
	RunBlocking(ctx, cache.Store("missing.example", 119, IPVersion::Auto, {}, now));
	auto found = RunBlocking(ctx, cache.Find("missing.example", 119, IPVersion::Auto, now + std::chrono::seconds{4}));
	BOOST_REQUIRE(found.has_value());
	BOOST_CHECK(found->empty());
	BOOST_CHECK(!RunBlocking(ctx, cache.Find("missing.example", 119, IPVersion::Auto, now + DnsCache::NEGATIVE_TTL)));
}

BOOST_AUTO_TEST_CASE(DnsCache_KeyIncludesPortAndVersion)
{
	asio::io_context ctx;
	DnsCache cache(asio::make_strand(ctx.get_executor()));
	auto now = Clock::now();
	RunBlocking(ctx, cache.Store("news.example", 119, IPVersion::Auto, OneEndpoint(119), now));
	BOOST_CHECK(!RunBlocking(ctx, cache.Find("news.example", 563, IPVersion::Auto, now)));
	BOOST_CHECK(!RunBlocking(ctx, cache.Find("news.example", 119, IPVersion::V4, now)));
	BOOST_CHECK(!RunBlocking(ctx, cache.Find("other.example", 119, IPVersion::Auto, now)));
}

BOOST_AUTO_TEST_CASE(DnsCache_CapsAtMaxEntries)
{
	asio::io_context ctx;
	DnsCache cache(asio::make_strand(ctx.get_executor()));
	auto now = Clock::now();
	for (size_t i = 0; i <= DnsCache::MAX_ENTRIES; ++i)
	{
		RunBlocking(ctx, cache.Store("host" + std::to_string(i) + ".example", 119, IPVersion::Auto, OneEndpoint(119), now));
	}
	BOOST_CHECK(!RunBlocking(ctx, cache.Find("host0.example", 119, IPVersion::Auto, now)));
	BOOST_CHECK(RunBlocking(ctx, cache.Find("host" + std::to_string(DnsCache::MAX_ENTRIES) + ".example", 119, IPVersion::Auto, now)));
}

BOOST_AUTO_TEST_CASE(DnsCache_InvalidateRemoves)
{
	asio::io_context ctx;
	DnsCache cache(asio::make_strand(ctx.get_executor()));
	auto now = Clock::now();
	RunBlocking(ctx, cache.Store("news.example", 119, IPVersion::Auto, OneEndpoint(119), now));
	RunBlocking(ctx, cache.Invalidate("news.example", 119, IPVersion::Auto));
	BOOST_CHECK(!RunBlocking(ctx, cache.Find("news.example", 119, IPVersion::Auto, now)));
}

// Each caller owns its keys, so Find after Store must see its own value; callers run on four executors.
BOOST_AUTO_TEST_CASE(DnsCache_ConcurrentCallersFromSeveralExecutors)
{
	async::ExecutorPool pool{4};
	DnsCache cache(asio::make_strand(pool.Next()));
	auto now = Clock::now();
	std::atomic<int> finished{0};
	std::atomic<int> wrong{0};

	auto caller = [&cache, &finished, &wrong, now](int id) -> Awaitable<void> {
		for (int i = 0; i < 200; ++i)
		{
			const std::string host = "host" + std::to_string(id) + "-" + std::to_string(i % 8) + ".example";
			co_await cache.Store(host, 119, IPVersion::Auto, OneEndpoint(119), now);
			auto found = co_await cache.Find(host, 119, IPVersion::Auto, now);
			if (!found || found->size() != 1)
			{
				wrong.fetch_add(1);
			}
			co_await cache.Invalidate(host, 119, IPVersion::Auto);
		}
		finished.fetch_add(1);
	};
	for (int id = 0; id < 4; ++id)
	{
		asio::co_spawn(pool.Next(), caller(id), asio::detached);
	}

	for (int waited = 0; finished.load() < 4 && waited < 10000; waited += 5)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds{5});
	}
	pool.Stop();
	BOOST_CHECK_EQUAL(finished.load(), 4);
	BOOST_CHECK_EQUAL(wrong.load(), 0);
}

// Callers share one key, so Store, Find and Invalidate interleave; a hit must always carry the one endpoint stored.
BOOST_AUTO_TEST_CASE(DnsCache_ConcurrentCallersOnOneKey)
{
	async::ExecutorPool pool{4};
	DnsCache cache(asio::make_strand(pool.Next()));
	auto now = Clock::now();
	std::atomic<int> finished{0};
	std::atomic<int> wrong{0};

	auto caller = [&cache, &finished, &wrong, now]() -> Awaitable<void> {
		for (int i = 0; i < 200; ++i)
		{
			co_await cache.Store("shared.example", 119, IPVersion::Auto, OneEndpoint(119), now);
			auto found = co_await cache.Find("shared.example", 119, IPVersion::Auto, now);
			if (found && found->size() != 1)
			{
				wrong.fetch_add(1);
			}
			co_await cache.Invalidate("shared.example", 119, IPVersion::Auto);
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
BOOST_AUTO_TEST_CASE(DnsCache_CallsAfterCloseReturnWithoutWaitingOnStrand)
{
	asio::io_context stranded(1);
	asio::io_context caller(1);
	auto guard = asio::make_work_guard(caller);
	std::thread runner{[&caller] { caller.run(); }};

	DnsCache cache(asio::make_strand(stranded.get_executor()));
	cache.Close();
	auto found = asio::co_spawn(caller, cache.Find("news.example", 119, IPVersion::Auto, Clock::now()), asio::use_future);
	const bool ready = found.wait_for(std::chrono::seconds{2}) == std::future_status::ready;

	guard.reset();
	caller.stop();
	runner.join();
	BOOST_REQUIRE(ready);
	BOOST_CHECK(!found.get());
}

BOOST_AUTO_TEST_SUITE_END()
