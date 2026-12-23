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

#include <array>

#include "RefusalPolicy.h"

using namespace network::nntp;

BOOST_AUTO_TEST_SUITE(NetworkTest)

namespace
{

using Clock = RefusalPolicy::Clock;

const std::array<int, 1> ONE{1};

} // namespace

// The second refusal within PIN_TIME pins the server; the first one does not.
BOOST_AUTO_TEST_CASE(RefusalPolicy_SecondRefusalPinsTheServer)
{
	RefusalPolicy policy;
	policy.Reset(ONE);
	const Clock::time_point start = Clock::now();
	BOOST_CHECK(!policy.Refuse(1, start, true));
	BOOST_CHECK(!policy.Pinned(1, start));
	BOOST_CHECK(policy.Refuse(1, start, true));
	BOOST_CHECK(policy.Pinned(1, start));
	BOOST_CHECK(!policy.Refuse(1, start, true));
}

BOOST_AUTO_TEST_CASE(RefusalPolicy_AcceptBetweenRefusalsResetsTheCount)
{
	RefusalPolicy policy;
	policy.Reset(ONE);
	const Clock::time_point start = Clock::now();
	BOOST_CHECK(!policy.Refuse(1, start, true));
	policy.Accept(1);
	BOOST_CHECK(!policy.Refuse(1, start, true));
	BOOST_CHECK(!policy.Pinned(1, start));
}

// Two refusals far apart are two transient faults, not a pin.
BOOST_AUTO_TEST_CASE(RefusalPolicy_RefusalsOutsidePinTimeDoNotCombine)
{
	RefusalPolicy policy;
	policy.Reset(ONE);
	const Clock::time_point start = Clock::now();
	BOOST_CHECK(!policy.Refuse(1, start, true));
	BOOST_CHECK(!policy.Refuse(1, start + RefusalPolicy::PIN_TIME + std::chrono::seconds(1), true));
	BOOST_CHECK(!policy.Pinned(1, start + RefusalPolicy::PIN_TIME + std::chrono::seconds(1)));
}

BOOST_AUTO_TEST_CASE(RefusalPolicy_PinEndsAfterPinTime)
{
	RefusalPolicy policy;
	policy.Reset(ONE);
	const Clock::time_point start = Clock::now();
	BOOST_REQUIRE(!policy.Refuse(1, start, true));
	BOOST_REQUIRE(policy.Refuse(1, start, true));
	BOOST_CHECK(policy.Pinned(1, start + RefusalPolicy::PIN_TIME - std::chrono::seconds(1)));
	BOOST_CHECK(!policy.Pinned(1, start + RefusalPolicy::PIN_TIME));
}

// After a pin ends the refusals count from the start again: one refusal does not pin the server.
BOOST_AUTO_TEST_CASE(RefusalPolicy_RefusalsAfterPinEndStartOver)
{
	RefusalPolicy policy;
	policy.Reset(ONE);
	const Clock::time_point start = Clock::now();
	BOOST_REQUIRE(!policy.Refuse(1, start, true));
	BOOST_REQUIRE(policy.Refuse(1, start, true));
	const Clock::time_point later = start + RefusalPolicy::PIN_TIME;
	BOOST_CHECK(!policy.Refuse(1, later, true));
	BOOST_CHECK(!policy.Pinned(1, later));
}

// A lapsed pin is reported once, so the owner can lift what the pin held.
BOOST_AUTO_TEST_CASE(RefusalPolicy_TakeLapsedReportsEachEndedPinOnce)
{
	RefusalPolicy policy;
	policy.Reset(ONE);
	const Clock::time_point start = Clock::now();
	BOOST_REQUIRE(!policy.Refuse(1, start, true));
	BOOST_REQUIRE(policy.Refuse(1, start, true));
	BOOST_CHECK(policy.TakeLapsed(start + RefusalPolicy::PIN_TIME - std::chrono::seconds(1)).empty());
	const std::vector<int> lapsed = policy.TakeLapsed(start + RefusalPolicy::PIN_TIME);
	BOOST_REQUIRE_EQUAL(lapsed.size(), 1u);
	BOOST_CHECK_EQUAL(lapsed[0], 1);
	BOOST_CHECK(policy.TakeLapsed(start + RefusalPolicy::PIN_TIME).empty());
}

BOOST_AUTO_TEST_CASE(RefusalPolicy_NextExpiryIsTheEarliestActivePin)
{
	RefusalPolicy policy;
	const std::array<int, 2> ids{1, 2};
	policy.Reset(ids);
	const Clock::time_point start = Clock::now();
	BOOST_CHECK(!policy.NextExpiry().has_value());
	BOOST_REQUIRE(!policy.Refuse(1, start, true));
	BOOST_REQUIRE(policy.Refuse(1, start, true));
	BOOST_REQUIRE(!policy.Refuse(2, start + std::chrono::seconds(60), true));
	BOOST_REQUIRE(policy.Refuse(2, start + std::chrono::seconds(60), true));
	BOOST_REQUIRE(policy.NextExpiry().has_value());
	BOOST_CHECK(*policy.NextExpiry() == start + RefusalPolicy::PIN_TIME);
}

BOOST_AUTO_TEST_CASE(RefusalPolicy_ResetForgetsRefusalsAndPins)
{
	RefusalPolicy policy;
	policy.Reset(ONE);
	const Clock::time_point start = Clock::now();
	BOOST_REQUIRE(!policy.Refuse(1, start, true));
	BOOST_REQUIRE(policy.Refuse(1, start, true));
	policy.Reset(ONE);
	BOOST_CHECK(!policy.Pinned(1, start));
	BOOST_CHECK(!policy.Refuse(1, start, true));
}

// An untimed pin (Auto) holds until Reset: no time ends it, so nothing lapses or schedules a wake-up.
BOOST_AUTO_TEST_CASE(RefusalPolicy_UntimedPinHoldsUntilReset)
{
	RefusalPolicy policy;
	policy.Reset(ONE);
	const Clock::time_point start = Clock::now();
	BOOST_REQUIRE(!policy.Refuse(1, start, false));
	BOOST_REQUIRE(policy.Refuse(1, start, false));
	const Clock::time_point later = start + std::chrono::hours(24);
	BOOST_CHECK(policy.Pinned(1, later));
	BOOST_CHECK(policy.TakeLapsed(later).empty());
	BOOST_CHECK(!policy.NextExpiry().has_value());
	policy.Reset(ONE);
	BOOST_CHECK(!policy.Pinned(1, later));
}

BOOST_AUTO_TEST_CASE(RefusalPolicy_IgnoresUnknownServers)
{
	RefusalPolicy policy;
	policy.Reset(ONE);
	const Clock::time_point start = Clock::now();
	BOOST_CHECK(!policy.Refuse(2, start, true));
	BOOST_CHECK(!policy.Pinned(2, start));
	policy.Accept(2);
}

BOOST_AUTO_TEST_SUITE_END()
