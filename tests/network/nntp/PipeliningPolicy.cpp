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

#include "PipeliningPolicy.h"

using namespace network::nntp;

BOOST_AUTO_TEST_SUITE(PipeliningPolicyTests)

// The second refusal with no accepted fetch in between pins the server; the first one does not.
BOOST_AUTO_TEST_CASE(PipeliningPolicy_SecondRefusalPinsTheServer)
{
	PipeliningPolicy policy;
	const std::array<int, 1> ids{1};
	policy.Reset(ids);
	BOOST_CHECK(!policy.Refuse(1));
	BOOST_CHECK(!policy.IsRejected(1));
	BOOST_CHECK(policy.Refuse(1));
	BOOST_CHECK(policy.IsRejected(1));
	BOOST_CHECK(!policy.Refuse(1));
}

BOOST_AUTO_TEST_CASE(PipeliningPolicy_AcceptBetweenRefusalsResetsTheCount)
{
	PipeliningPolicy policy;
	const std::array<int, 1> ids{1};
	policy.Reset(ids);
	BOOST_CHECK(!policy.Refuse(1));
	policy.Accept(1);
	BOOST_CHECK(!policy.Refuse(1));
	BOOST_CHECK(!policy.IsRejected(1));
}

BOOST_AUTO_TEST_CASE(PipeliningPolicy_ResetForgetsRefusals)
{
	PipeliningPolicy policy;
	const std::array<int, 1> ids{1};
	policy.Reset(ids);
	BOOST_REQUIRE(!policy.Refuse(1));
	BOOST_REQUIRE(policy.Refuse(1));
	policy.Reset(ids);
	BOOST_CHECK(!policy.IsRejected(1));
}

BOOST_AUTO_TEST_CASE(PipeliningPolicy_DepthIsEmptyWithoutMeasurement)
{
	PipeliningPolicy policy;
	const std::array<int, 1> ids{1};
	policy.Reset(ids);
	BOOST_CHECK(!policy.Depth(2, 100, 4, 10).has_value());
	BOOST_CHECK(policy.Depth(1, 100, 4, 10).has_value());
}

// Without busy-wire samples the depth is the probe: it starts at four and rises by one on each idle wait.
BOOST_AUTO_TEST_CASE(PipeliningPolicy_ProbeRisesOnIdleWaits)
{
	PipeliningPolicy policy;
	const std::array<int, 1> ids{1};
	policy.Reset(ids);
	WireSample idle;
	idle.latency = 0.05;
	idle.idle = true;
	for (int i = 0; i < 3; i++)
	{
		policy.RecordWire(1, 100, idle);
	}
	BOOST_CHECK_EQUAL(policy.Depth(1, 100, 1, 1000).value(), 7U);
}

BOOST_AUTO_TEST_CASE(PipeliningPolicy_ProbeStopsAtMaxDepth)
{
	PipeliningPolicy policy;
	const std::array<int, 1> ids{1};
	policy.Reset(ids);
	WireSample idle;
	idle.idle = true;
	for (int i = 0; i < 100; i++)
	{
		policy.RecordWire(1, 100, idle);
	}
	BOOST_CHECK_EQUAL(policy.Depth(1, 100, 1, 1000).value(), MAX_PIPELINE_DEPTH);
}

// A busy wire gap switches the depth to the formula: latency 0.2 s over a 0.1 s wire gap needs four requests.
BOOST_AUTO_TEST_CASE(PipeliningPolicy_BusyGapUsesTheWireFormula)
{
	PipeliningPolicy policy;
	const std::array<int, 1> ids{1};
	policy.Reset(ids);
	WireSample busy;
	busy.latency = 0.2;
	busy.hasLatency = true;
	busy.gap = 0.1;
	busy.hasGap = true;
	policy.RecordWire(1, 100, busy);
	BOOST_CHECK_EQUAL(policy.Depth(1, 100, 1, 1000).value(), PipelineDepthFromWire(0.2, 0.1));
	BOOST_CHECK_EQUAL(policy.Depth(1, 100, 1, 1000).value(), 4U);
}

// Gap samples leave the window after 60 seconds; the depth then falls back to the probe.
BOOST_AUTO_TEST_CASE(PipeliningPolicy_GapSamplesExpire)
{
	PipeliningPolicy policy;
	const std::array<int, 1> ids{1};
	policy.Reset(ids);
	WireSample busy;
	busy.latency = 0.2;
	busy.hasLatency = true;
	busy.gap = 0.1;
	busy.hasGap = true;
	policy.RecordWire(1, 100, busy);
	BOOST_CHECK_EQUAL(policy.Depth(1, 160, 1, 1000).value(), 4U);
}

// A busy gap resets the probe, so when the gap samples expire the depth restarts from the floor, not the old probe.
BOOST_AUTO_TEST_CASE(PipeliningPolicy_BusyGapResetsTheProbe)
{
	PipeliningPolicy policy;
	const std::array<int, 1> ids{1};
	policy.Reset(ids);
	WireSample idle;
	idle.idle = true;
	for (int i = 0; i < 3; i++)
	{
		policy.RecordWire(1, 100, idle);
	}
	WireSample busy;
	busy.latency = 0.2;
	busy.hasLatency = true;
	busy.gap = 0.1;
	busy.hasGap = true;
	policy.RecordWire(1, 100, busy);
	BOOST_CHECK_EQUAL(policy.Depth(1, 160, 1, 1000).value(), 4U);
}

BOOST_AUTO_TEST_SUITE_END()
