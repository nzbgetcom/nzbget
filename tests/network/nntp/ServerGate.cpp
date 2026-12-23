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

#include "ServerGate.h"

BOOST_AUTO_TEST_SUITE(NetworkTest)

using namespace network::nntp;

// A server that has never refused a dial is never paced: a healthy fleet dials all its slots at once.
BOOST_AUTO_TEST_CASE(ServerGate_HealthyServerIsNeverPaced)
{
	ServerGate gate(60);
	gate.DialStarted(1, 100);
	BOOST_CHECK(gate.MayDial(1, 100));
	BOOST_CHECK(gate.MayDial(1, 100));
}

BOOST_AUTO_TEST_CASE(ServerGate_FailedDialWaitsRetryIntervalBeforeTheNextOne)
{
	ServerGate gate(60);
	gate.DialFailed(1, 100);
	BOOST_CHECK(!gate.MayDial(1, 159));
	BOOST_CHECK(gate.MayDial(1, 160));
}

// The first dial after the wait is a probe: while it is in flight no other dial to the server starts, even after
// the wait itself has passed. The probe expires after 100 s here, so the check at 220 is the probe, not the wait.
BOOST_AUTO_TEST_CASE(ServerGate_ProbeInFlightBlocksOtherDials)
{
	ServerGate gate(60, 100);
	gate.DialFailed(1, 100);
	BOOST_REQUIRE(gate.MayDial(1, 160));
	gate.DialStarted(1, 160);
	BOOST_CHECK(!gate.MayDial(1, 230));
	BOOST_CHECK(!gate.MayDial(1, 259));
	BOOST_CHECK(gate.MayDial(1, 260));
}

// The probe is refused after the wait: the next wait doubles.
BOOST_AUTO_TEST_CASE(ServerGate_RefusedProbeDoublesTheWait)
{
	ServerGate gate(60);
	gate.DialFailed(1, 100);
	gate.DialStarted(1, 160);
	gate.DialFailed(1, 170);
	BOOST_CHECK(!gate.MayDial(1, 289));
	BOOST_CHECK(gate.MayDial(1, 290));
}

// Refusals that arrive inside one wait are one episode: they do not escalate the wait again.
BOOST_AUTO_TEST_CASE(ServerGate_FailuresInsideOneWaitEscalateOnce)
{
	ServerGate gate(60);
	gate.DialFailed(1, 100);
	gate.DialFailed(1, 110);
	gate.DialFailed(1, 120);
	BOOST_CHECK(!gate.MayDial(1, 179));
	BOOST_CHECK(gate.MayDial(1, 180));
}

// Waits of 1, 2, 4 and then 8 times the retry interval; further refusals stay at 8.
BOOST_AUTO_TEST_CASE(ServerGate_WaitStopsGrowingAtEightTimesTheRetryInterval)
{
	ServerGate gate(60);
	gate.DialFailed(1, 100); // wait 60, next dial at 160
	gate.DialStarted(1, 160);
	gate.DialFailed(1, 161); // wait 120, next at 281
	gate.DialStarted(1, 281);
	gate.DialFailed(1, 282); // wait 240, next at 522
	gate.DialStarted(1, 522);
	gate.DialFailed(1, 523); // wait 480, next at 1003
	gate.DialStarted(1, 1003);
	gate.DialFailed(1, 1004); // capped: wait 480, next at 1484
	BOOST_CHECK(!gate.MayDial(1, 1483));
	BOOST_CHECK(gate.MayDial(1, 1484));
}

// A success gives back one step, so the fleet ramps back gradually instead of all at once.
BOOST_AUTO_TEST_CASE(ServerGate_SuccessGivesBackOneStepOfTheWait)
{
	ServerGate gate(60);
	gate.DialFailed(1, 100);
	gate.DialStarted(1, 160);
	gate.DialFailed(1, 161); // two steps: wait 120
	gate.DialStarted(1, 281);
	gate.DialSucceeded(1, 290);
	BOOST_CHECK(!gate.MayDial(1, 349));
	BOOST_CHECK(gate.MayDial(1, 350));
}

// A probe whose lease ended without a dial outcome is released at once, and the wait it set still applies.
BOOST_AUTO_TEST_CASE(ServerGate_AbandonedProbeReleasesServerWithoutPenalty)
{
	ServerGate gate(60, 300);
	gate.DialFailed(1, 100);
	gate.DialStarted(1, 160);
	gate.DialAbandoned(1);
	BOOST_CHECK(!gate.MayDial(1, 219));
	BOOST_CHECK(gate.MayDial(1, 220));
}

// A probe that is lost without any release still frees the server after probeExpiry.
BOOST_AUTO_TEST_CASE(ServerGate_LostProbeExpires)
{
	ServerGate gate(60, 100);
	gate.DialFailed(1, 100);
	gate.DialStarted(1, 160);
	BOOST_CHECK(!gate.MayDial(1, 230));
	BOOST_CHECK(gate.MayDial(1, 260));
}

BOOST_AUTO_TEST_CASE(ServerGate_OtherServersAreNotAffected)
{
	ServerGate gate(60);
	gate.DialFailed(1, 100);
	BOOST_CHECK(gate.MayDial(2, 100));
	BOOST_CHECK(gate.MayDial(0, 100));
}

BOOST_AUTO_TEST_CASE(ServerGate_ZeroRetryIntervalNeverPaces)
{
	ServerGate gate(0);
	gate.DialFailed(1, 100);
	gate.DialStarted(1, 100);
	BOOST_CHECK(gate.MayDial(1, 100));
}

BOOST_AUTO_TEST_CASE(ServerGate_RetryAtEmptyWhenHealthy)
{
	ServerGate gate(60);
	BOOST_CHECK(!gate.RetryAt(1, 100).has_value());
}

// RetryAt is the moment MayDial turns true: the wait while no probe is out, then the probe's own end.
BOOST_AUTO_TEST_CASE(ServerGate_RetryAtIsNextDialOrProbeEnd)
{
	ServerGate gate(10, 300);
	gate.DialFailed(1, 100);
	BOOST_REQUIRE_EQUAL(gate.RetryAt(1, 100).value_or(-1), 110);
	BOOST_CHECK_EQUAL(gate.RetryAt(1, 109).value_or(-1), 110);

	gate.DialStarted(1, 110);
	BOOST_REQUIRE_EQUAL(gate.RetryAt(1, 115).value_or(-1), 410);
	BOOST_CHECK(!gate.RetryAt(1, 410).has_value());
}

// The dispatcher clock is monotonic since boot, so it can be small: an unpaced server still dials at once, and a
// failure at a small time waits exactly one retry interval.
BOOST_AUTO_TEST_CASE(ServerGate_SmallMonotonicTimeDoesNotPace)
{
	ServerGate gate(10);
	BOOST_CHECK(gate.MayDial(1, 5));
	gate.DialFailed(1, 5);
	BOOST_CHECK(!gate.MayDial(1, 14));
	BOOST_CHECK(gate.MayDial(1, 15));
}

BOOST_AUTO_TEST_CASE(ServerGate_NegativeIntervalsAreClamped)
{
	ServerGate negativeRetry(-60, -30);
	negativeRetry.DialFailed(1, 100);
	BOOST_CHECK(negativeRetry.MayDial(1, 100));
	BOOST_CHECK(!negativeRetry.RetryAt(1, 100).has_value());

	// A negative probe expiry clamps to zero: a probe blocks only until the wait itself ends.
	ServerGate negativeProbe(60, -300);
	negativeProbe.DialFailed(1, 100);
	negativeProbe.DialStarted(1, 160);
	BOOST_CHECK_EQUAL(negativeProbe.RetryAt(1, 160).value_or(-1), 220);
	BOOST_CHECK(!negativeProbe.MayDial(1, 219));
	BOOST_CHECK(negativeProbe.MayDial(1, 220));
}

BOOST_AUTO_TEST_CASE(ServerGate_SaturatesNearInt64Max)
{
	const int64_t max = std::numeric_limits<int64_t>::max();

	// Doubling a huge retry interval saturates instead of overflowing.
	const int64_t hugeRetry = max / 2 + 1;
	ServerGate huge(hugeRetry);
	huge.DialFailed(1, 100);
	BOOST_CHECK_EQUAL(huge.RetryAt(1, 100).value_or(-1), 100 + hugeRetry);
	huge.DialFailed(1, 100 + hugeRetry);
	BOOST_CHECK_EQUAL(huge.RetryAt(1, 100 + hugeRetry).value_or(-1), max);
	BOOST_CHECK(!huge.MayDial(1, max - 1));
	BOOST_CHECK(huge.MayDial(1, max));

	// Adding the wait and the probe expiry to a late monotonic time saturates too.
	ServerGate late(60, 300);
	late.DialFailed(1, max - 10);
	BOOST_CHECK_EQUAL(late.RetryAt(1, max - 10).value_or(-1), max);
	BOOST_CHECK(!late.MayDial(1, max - 1));
	late.DialStarted(1, max - 5);
	BOOST_CHECK_EQUAL(late.RetryAt(1, max - 5).value_or(-1), max);
	late.DialFailed(1, max);
	BOOST_CHECK(!late.RetryAt(1, max).has_value());
	BOOST_CHECK(late.MayDial(1, max));
}

BOOST_AUTO_TEST_SUITE_END()
