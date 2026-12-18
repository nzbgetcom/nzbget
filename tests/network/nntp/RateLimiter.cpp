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

#include "RateLimiter.h"
#include <boost/test/unit_test.hpp>

BOOST_AUTO_TEST_SUITE(RateLimiterSuite)

constexpr int64_t SEC = 1'000'000'000;

BOOST_AUTO_TEST_CASE(RateLimiter_ZeroRateNeverDelays)
{
	network::nntp::RateLimiter limiter;
	BOOST_CHECK_EQUAL(limiter.AcquireDelay(1 << 20, 0).count(), 0);
}

BOOST_AUTO_TEST_CASE(RateLimiter_PacesBytesOnVirtualTimeline)
{
	network::nntp::RateLimiter limiter(1'000'000);

	BOOST_CHECK_EQUAL(limiter.AcquireDelay(500'000, 0).count(), 0);
	BOOST_CHECK_EQUAL(limiter.AcquireDelay(500'000, 0).count(), 500'000);
	BOOST_CHECK_EQUAL(limiter.AcquireDelay(500'000, 0).count(), 1'000'000);
}

BOOST_AUTO_TEST_CASE(RateLimiter_DebtDrainsWithTime)
{
	network::nntp::RateLimiter limiter(1'000'000);
	limiter.AcquireDelay(500'000, 0);

	BOOST_CHECK_EQUAL(limiter.AcquireDelay(0, SEC / 4).count(), 250'000);
	BOOST_CHECK_EQUAL(limiter.AcquireDelay(0, SEC).count(), 0);
}

BOOST_AUTO_TEST_CASE(RateLimiter_BurstKeepsAllDebt)
{
	network::nntp::RateLimiter limiter(1'000'000);

	// 10 x 500 KB at 1 MB/s: the last one waits for the 4.5 s of debt booked before it.
	std::chrono::microseconds delay{0};
	for (int i = 0; i < 10; ++i)
	{
		delay = limiter.AcquireDelay(500'000, 0);
	}
	BOOST_CHECK_EQUAL(delay.count(), 4'500'000);
}

BOOST_AUTO_TEST_CASE(RateLimiter_LiveRateChangeRescalesDebt)
{
	network::nntp::RateLimiter limiter(100'000);
	limiter.AcquireDelay(100'000, 0); // 1 s of debt at 100 KB/s

	limiter.SetRateLimit(500'000, 0);

	// The remaining 100 KB of debt is 0.2 s at 500 KB/s.
	BOOST_CHECK_EQUAL(limiter.AcquireDelay(0, 0).count(), 200'000);

	limiter.SetRateLimit(0, 0);
	BOOST_CHECK_EQUAL(limiter.AcquireDelay(0, 0).count(), 0);
}

BOOST_AUTO_TEST_SUITE_END()
