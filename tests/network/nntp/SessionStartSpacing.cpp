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

#include "daemon/network/nntp/SessionStartSpacing.h"

using namespace network::nntp;
using namespace std::chrono_literals;

BOOST_AUTO_TEST_SUITE(SessionStartSpacingSuite)

BOOST_AUTO_TEST_CASE(ZeroIntervalNeverHoldsASessionStart)
{
	SessionStartSpacing spacing(0ms);
	spacing.Started(1, 1000);
	BOOST_CHECK_EQUAL(spacing.WaitMs(1, 1000), 0);
}

BOOST_AUTO_TEST_CASE(NoStartYetMeansNoWait)
{
	SessionStartSpacing spacing(150ms);
	BOOST_CHECK_EQUAL(spacing.WaitMs(1, 1000), 0);
}

BOOST_AUTO_TEST_CASE(SecondStartWaitsForTheRemainderOfTheInterval)
{
	SessionStartSpacing spacing(150ms);
	spacing.Started(1, 1000);
	BOOST_CHECK_EQUAL(spacing.WaitMs(1, 1049), 101);
	BOOST_CHECK_EQUAL(spacing.WaitMs(1, 1150), 0);
}

BOOST_AUTO_TEST_CASE(SpacingIsPerServer)
{
	SessionStartSpacing spacing(150ms);
	spacing.Started(1, 1000);
	BOOST_CHECK_EQUAL(spacing.WaitMs(2, 1000), 0);
}

BOOST_AUTO_TEST_CASE(RestartedStartMovesTheNextOne)
{
	SessionStartSpacing spacing(150ms);
	spacing.Started(1, 1000);
	spacing.Started(1, 1100);
	BOOST_CHECK_EQUAL(spacing.WaitMs(1, 1200), 50);
}

// RFC 8305 §5: the recommended minimum is 100 ms and the upper bound is 2 s.
BOOST_AUTO_TEST_CASE(IntervalIsBoundedToTheRfcRange)
{
	SessionStartSpacing tooShort(10ms);
	tooShort.Started(1, 0);
	BOOST_CHECK_EQUAL(tooShort.WaitMs(1, 99), 1);
	BOOST_CHECK_EQUAL(tooShort.WaitMs(1, 100), 0);

	SessionStartSpacing tooLong(5s);
	tooLong.Started(1, 0);
	BOOST_CHECK_EQUAL(tooLong.WaitMs(1, 1999), 1);
	BOOST_CHECK_EQUAL(tooLong.WaitMs(1, 2000), 0);
}

BOOST_AUTO_TEST_CASE(NegativeIntervalIsRaisedToTheMinimum)
{
	SessionStartSpacing spacing(-150ms);
	spacing.Started(1, 0);
	BOOST_CHECK_EQUAL(spacing.WaitMs(1, 99), 1);
}

BOOST_AUTO_TEST_SUITE_END()
