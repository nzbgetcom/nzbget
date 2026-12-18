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

#include "ServerStatusLatency.h"

using namespace std::chrono_literals;
using network::nntp::ServerStatusLatency;

BOOST_AUTO_TEST_SUITE(ServerStatusLatencySuite)

BOOST_AUTO_TEST_CASE(ServerStatusLatency_NoBudgetBeforeMinSamples)
{
	ServerStatusLatency latency;
	for (size_t i = 0; i + 1 < ServerStatusLatency::MIN_SAMPLES; ++i)
	{
		latency.Observe(1, 200ms);
	}
	BOOST_CHECK(!latency.Budget(1).has_value());

	latency.Observe(1, 200ms);
	BOOST_CHECK(latency.Budget(1).has_value());
}

BOOST_AUTO_TEST_CASE(ServerStatusLatency_BudgetHasFloorForFastServer)
{
	ServerStatusLatency latency;
	for (size_t i = 0; i < ServerStatusLatency::MIN_SAMPLES; ++i)
	{
		latency.Observe(1, 200ms);
	}
	BOOST_REQUIRE(latency.Budget(1).has_value());
	BOOST_CHECK_EQUAL(latency.Budget(1)->count(), ServerStatusLatency::FLOOR.count());
}

BOOST_AUTO_TEST_CASE(ServerStatusLatency_BudgetFollowsSlowServer)
{
	ServerStatusLatency latency;
	for (size_t i = 0; i < ServerStatusLatency::MIN_SAMPLES; ++i)
	{
		latency.Observe(1, 30s);
	}
	BOOST_REQUIRE(latency.Budget(1).has_value());
	// The mean is 30 s and the variance is zero, so the timer is the mean itself.
	BOOST_CHECK_GE(latency.Budget(1)->count(), 29000);
	BOOST_CHECK_LE(latency.Budget(1)->count(), 31000);
}

// RFC 6298 with 20 samples of 30 s, then one of 50 s: the variance is about 63 ms before the last sample, so the
// variance becomes 0.75 * 63 + 0.25 * 20000 = 5047.5 ms (computed from the old mean), and the mean 32500 ms; the
// timer is 32500 + 4 * 5047.5 = 52690 ms. Updating the mean first would give 50190 ms.
BOOST_AUTO_TEST_CASE(ServerStatusLatency_FollowsRfc6298Order)
{
	ServerStatusLatency latency;
	for (size_t i = 0; i < ServerStatusLatency::MIN_SAMPLES; ++i)
	{
		latency.Observe(1, 30s);
	}
	latency.Observe(1, 50s);
	BOOST_REQUIRE(latency.Budget(1).has_value());
	BOOST_CHECK_GE(latency.Budget(1)->count(), 52640);
	BOOST_CHECK_LE(latency.Budget(1)->count(), 52740);
}

BOOST_AUTO_TEST_CASE(ServerStatusLatency_BudgetHasCeiling)
{
	ServerStatusLatency latency;
	for (size_t i = 0; i < ServerStatusLatency::MIN_SAMPLES; ++i)
	{
		latency.Observe(1, 300s);
	}
	BOOST_REQUIRE(latency.Budget(1).has_value());
	BOOST_CHECK_EQUAL(latency.Budget(1)->count(), ServerStatusLatency::CEILING.count());
}

BOOST_AUTO_TEST_CASE(ServerStatusLatency_ServersAreSeparate)
{
	ServerStatusLatency latency;
	for (size_t i = 0; i < ServerStatusLatency::MIN_SAMPLES; ++i)
	{
		latency.Observe(1, 200ms);
	}
	BOOST_CHECK(latency.Budget(1).has_value());
	BOOST_CHECK(!latency.Budget(2).has_value());
}

BOOST_AUTO_TEST_CASE(ServerStatusLatency_ClearForgetsSamples)
{
	ServerStatusLatency latency;
	for (size_t i = 0; i < ServerStatusLatency::MIN_SAMPLES; ++i)
	{
		latency.Observe(1, 200ms);
	}
	latency.Clear();
	BOOST_CHECK(!latency.Budget(1).has_value());
}

BOOST_AUTO_TEST_SUITE_END()
