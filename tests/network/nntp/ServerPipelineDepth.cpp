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

#include "PipelineWindow.h"

using network::nntp::PipelineConnections;
using network::nntp::TailPipelineDepth;

BOOST_AUTO_TEST_SUITE(NetworkTest)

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

// A tail that does not divide evenly must still feed every connection in the same pass.
BOOST_AUTO_TEST_CASE(TailDepthRoundsUpToFillConnections)
{
	BOOST_CHECK_EQUAL(TailPipelineDepth(16, 5, 2), 3U);
	BOOST_CHECK_EQUAL(TailPipelineDepth(16, 3, 2), 2U);
	BOOST_CHECK_EQUAL(TailPipelineDepth(16, 2, 4), 1U);
	BOOST_CHECK_EQUAL(TailPipelineDepth(16, 7, 4), 2U);
}

// The tail is shared over the configured farm, or the open sessions when those exceed a lowered configuration.
BOOST_AUTO_TEST_CASE(TailConnectionsUseConfiguredFarmAndWarmIdleSessions)
{
	BOOST_CHECK_EQUAL(PipelineConnections(16, 4, 0), 16U);
	BOOST_CHECK_EQUAL(PipelineConnections(16, 4, 12), 16U);
	BOOST_CHECK_EQUAL(PipelineConnections(2, 4, 0), 4U);
	BOOST_CHECK_EQUAL(PipelineConnections(0, 0, 0), 1U);
}

BOOST_AUTO_TEST_SUITE_END()
