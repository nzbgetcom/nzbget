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

#include <cmath>
#include <limits>

#include "PipelineWindow.h"

using network::nntp::MAX_PIPELINE_DEPTH;
using network::nntp::PipelineDepthFromWire;
using network::nntp::TailPipelineDepth;

BOOST_AUTO_TEST_SUITE(ServerPipelineDepthSuite)

// Eight articles left for two connections at depth 16: one connection must not take them all, so each takes four.
BOOST_AUTO_TEST_CASE(TailDepthSharesTheQueueOverConnections)
{
	BOOST_CHECK_EQUAL(TailPipelineDepth(16, 8, 2), 4U);
}

// A long queue keeps the target: the tail rule only applies when the queue cannot feed every connection at the target.
BOOST_AUTO_TEST_CASE(TailDepthKeepsTargetWhileQueueIsLong)
{
	BOOST_CHECK_EQUAL(TailPipelineDepth(5, 100, 2), 5U);
}

// The last article of a file still needs one request in flight, and an empty queue never gives less than one.
BOOST_AUTO_TEST_CASE(TailDepthIsAtLeastOne)
{
	BOOST_CHECK_EQUAL(TailPipelineDepth(16, 1, 2), 1U);
	BOOST_CHECK_EQUAL(TailPipelineDepth(16, 0, 2), 1U);
}

// A server configured with no connections must not divide by zero; the queue alone bounds the depth.
BOOST_AUTO_TEST_CASE(TailDepthWithoutConnectionsIsNotDivided)
{
	BOOST_CHECK_EQUAL(TailPipelineDepth(16, 8, 0), 8U);
}

// Latency 0.2 s and wire gap 0.1 s: ceil((2 + 1) * 1.25) = 4 requests in flight keep the wire busy.
BOOST_AUTO_TEST_CASE(WireDepthAddsOneForTheRequestBeingSent)
{
	BOOST_CHECK_EQUAL(PipelineDepthFromWire(0.2, 0.1), 4U);
}

// (0.54 / 0.1 + 1) * 1.25 is 8 exactly in theory; the tolerance keeps rounding noise from adding a slot.
BOOST_AUTO_TEST_CASE(WireDepthIgnoresRoundingNoiseAboveWholeDemand)
{
	BOOST_CHECK_EQUAL(PipelineDepthFromWire(0.54, 0.1), 8U);
}

// No latency: the margin alone makes two requests, the floor of the Auto and Pipelined modes.
BOOST_AUTO_TEST_CASE(WireDepthIsTwoWithoutLatency)
{
	BOOST_CHECK_EQUAL(PipelineDepthFromWire(0.0, 0.1), 2U);
}

BOOST_AUTO_TEST_CASE(WireDepthIsTwoWithoutMeasurement)
{
	BOOST_CHECK_EQUAL(PipelineDepthFromWire(0.2, 0.0), 2U);
	BOOST_CHECK_EQUAL(PipelineDepthFromWire(-1.0, 0.1), 2U);
	BOOST_CHECK_EQUAL(PipelineDepthFromWire(std::numeric_limits<double>::quiet_NaN(), 0.1), 2U);
	BOOST_CHECK_EQUAL(PipelineDepthFromWire(0.2, std::numeric_limits<double>::infinity()), 2U);
}

BOOST_AUTO_TEST_CASE(WireDepthIsCappedAtMaxDepth)
{
	BOOST_CHECK_EQUAL(PipelineDepthFromWire(10.0, 0.001), MAX_PIPELINE_DEPTH);
	BOOST_CHECK_EQUAL(PipelineDepthFromWire(1e300, 1e-300), MAX_PIPELINE_DEPTH);
}

// Longer latency or a shorter wire gap never lowers the depth.
BOOST_AUTO_TEST_CASE(WireDepthGrowsWithLatencyAndShrinksWithWireGap)
{
	BOOST_CHECK_LE(PipelineDepthFromWire(0.1, 0.1), PipelineDepthFromWire(0.3, 0.1));
	BOOST_CHECK_LE(PipelineDepthFromWire(0.3, 0.2), PipelineDepthFromWire(0.3, 0.1));
}

BOOST_AUTO_TEST_SUITE_END()
