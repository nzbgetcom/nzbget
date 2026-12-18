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

#include "daemon/network/nntp/IdlePool.h"

using namespace network::nntp;
using namespace std::chrono_literals;

BOOST_AUTO_TEST_SUITE(IdlePoolSuite)

namespace
{

using Clock = std::chrono::steady_clock;

// Without a connection: the pool never looks at the connection, only at when the session went idle.
NntpSlot IdleSince(Clock::time_point since)
{
	NntpSlot slot;
	slot.idleSince = since;
	return slot;
}

} // namespace

BOOST_AUTO_TEST_CASE(TakeNewestReturnsTheSessionParkedLast)
{
	IdlePool pool;
	const Clock::time_point t0{};
	pool.Park(1, IdleSince(t0), t0);
	pool.Park(1, IdleSince(t0 + 5s), t0 + 5s);

	const auto taken = pool.TakeNewest(1);
	BOOST_REQUIRE(taken.has_value());
	BOOST_CHECK(taken->idleSince == t0 + 5s);
	BOOST_CHECK_EQUAL(pool.Count(1), 1U);
}

BOOST_AUTO_TEST_CASE(TakeNewestOfAServerWithoutSessionsIsEmpty)
{
	IdlePool pool;
	pool.Park(2, IdleSince(Clock::time_point{}), Clock::time_point{});

	BOOST_CHECK(!pool.TakeNewest(1).has_value());
	BOOST_CHECK_EQUAL(pool.Count(2), 1U);
}

BOOST_AUTO_TEST_CASE(ExtractExpiredTreatsASessionDueNowAsExpired)
{
	IdlePool pool;
	const Clock::time_point t0{};
	pool.Park(1, IdleSince(t0), t0);

	std::optional<Clock::time_point> nextDue;
	BOOST_CHECK_EQUAL(pool.ExtractExpired(t0 + 20s, 20s, nextDue).size(), 1U);
	BOOST_CHECK(!nextDue.has_value());
}

BOOST_AUTO_TEST_CASE(ExtractExpiredReturnsOnlySessionsPastTheHoldAndReportsTheNextExpiry)
{
	IdlePool pool;
	const Clock::time_point t0{};
	pool.Park(1, IdleSince(t0), t0);
	pool.Park(1, IdleSince(t0 + 10s), t0 + 10s);

	std::optional<Clock::time_point> nextDue;
	const auto expired = pool.ExtractExpired(t0 + 25s, 20s, nextDue);

	BOOST_REQUIRE_EQUAL(expired.size(), 1U);
	BOOST_CHECK_EQUAL(expired[0].serverId, 1);
	BOOST_CHECK(expired[0].slot.idleSince == t0);
	BOOST_CHECK_EQUAL(pool.Count(1), 1U);
	BOOST_REQUIRE(nextDue.has_value());
	BOOST_CHECK(*nextDue == t0 + 30s);
}

BOOST_AUTO_TEST_CASE(TrimOldestReturnsTheOldestSessionsBeyondTheLimitOfEachServer)
{
	IdlePool pool;
	const Clock::time_point t0{};
	pool.Park(1, IdleSince(t0), t0);
	pool.Park(1, IdleSince(t0 + 1s), t0 + 1s);
	pool.Park(1, IdleSince(t0 + 2s), t0 + 2s);
	pool.Park(2, IdleSince(t0), t0);

	const auto trimmed = pool.TrimOldest([](int serverId) { return serverId == 1 ? size_t{1} : size_t{5}; });

	BOOST_REQUIRE_EQUAL(trimmed.size(), 2U);
	BOOST_CHECK(trimmed[0].slot.idleSince == t0);
	BOOST_CHECK(trimmed[1].slot.idleSince == t0 + 1s);
	BOOST_CHECK_EQUAL(pool.Count(1), 1U);
	BOOST_CHECK_EQUAL(pool.Count(2), 1U);
}

BOOST_AUTO_TEST_CASE(DrainAllReturnsEverySessionAndEmptiesThePool)
{
	IdlePool pool;
	pool.Park(1, IdleSince(Clock::time_point{}), Clock::time_point{});
	pool.Park(2, IdleSince(Clock::time_point{}), Clock::time_point{});
	pool.Park(2, IdleSince(Clock::time_point{}), Clock::time_point{});

	BOOST_CHECK_EQUAL(pool.DrainAll().size(), 3U);
	BOOST_CHECK_EQUAL(pool.Count(1), 0U);
	BOOST_CHECK_EQUAL(pool.Count(2), 0U);
}

BOOST_AUTO_TEST_SUITE_END()
