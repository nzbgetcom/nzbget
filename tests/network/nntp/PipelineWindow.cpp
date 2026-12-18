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

#include "ConnectionSlot.h"
#include "PipelineWindow.h"

using network::nntp::PipelineWindow;

BOOST_AUTO_TEST_SUITE(PipelineWindowSuite)

using namespace network::nntp;

BOOST_AUTO_TEST_CASE(PipelineWindow_StartsAtMinimum)
{
	PipelineWindow window(2, 16);
	BOOST_CHECK_EQUAL(window.Window(), 2u);
}

// Auto and Pipelined start at four requests in flight, so a connection does not begin at the two that a fast link
// drains before the first measurement.
BOOST_AUTO_TEST_CASE(PipelineWindow_AutoAndPipelinedStartAtFour)
{
	ConnectionSlot autoSlot(LimitsFor(PipelineMode::Auto));
	BOOST_CHECK_EQUAL(autoSlot.Pipeline().Window(), 4u);
	ConnectionSlot pipelinedSlot(LimitsFor(PipelineMode::Pipelined));
	BOOST_CHECK_EQUAL(pipelinedSlot.Pipeline().Window(), 4u);
}

// The depth is the one the server's load asks for; nothing grows it on success.
BOOST_AUTO_TEST_CASE(PipelineWindow_FollowSetsDepth)
{
	PipelineWindow window(1, 16);
	window.Follow(5);
	BOOST_CHECK_EQUAL(window.Window(), 5u);
	window.Follow(3);
	BOOST_CHECK_EQUAL(window.Window(), 3u);
}

BOOST_AUTO_TEST_CASE(PipelineWindow_FollowClampsToBounds)
{
	PipelineWindow window(2, 16);
	window.Follow(0);
	BOOST_CHECK_EQUAL(window.Window(), 2u);
	window.Follow(100);
	BOOST_CHECK_EQUAL(window.Window(), 16u);
}

BOOST_AUTO_TEST_CASE(PipelineWindow_DisablePipeliningPinsWindowAtOne)
{
	PipelineWindow window(2, 16);
	window.Follow(8);
	window.DisablePipelining();
	BOOST_CHECK_EQUAL(window.Window(), 1u);
	window.Follow(8);
	BOOST_CHECK_EQUAL(window.Window(), 1u);
}

BOOST_AUTO_TEST_CASE(PipelineWindow_ZeroBoundsClampToOne)
{
	PipelineWindow window(0, 0);
	BOOST_CHECK_EQUAL(window.Window(), 1u);
	window.Follow(5);
	BOOST_CHECK_EQUAL(window.Window(), 1u);
}

BOOST_AUTO_TEST_CASE(PipelineWindow_SequentialModeNeverGrows)
{
	ConnectionSlot slot(LimitsFor(PipelineMode::Sequential));
	slot.Pipeline().Follow(8);
	BOOST_CHECK_EQUAL(slot.Pipeline().Window(), 1u);
}

BOOST_AUTO_TEST_CASE(PipelineWindow_PipelinedFollowsUpToMaximum)
{
	ConnectionSlot slot(LimitsFor(PipelineMode::Pipelined));
	slot.Pipeline().Follow(100);
	BOOST_CHECK_EQUAL(slot.Pipeline().Window(), MAX_PIPELINE_DEPTH);
}

BOOST_AUTO_TEST_CASE(PipelineWindow_RestartReturnsToMinimum)
{
	PipelineWindow window(2, 16);
	window.Follow(10);
	window.Restart();
	BOOST_CHECK_EQUAL(window.Window(), 2u);
}

BOOST_AUTO_TEST_CASE(PipelineWindow_RestartKeepsRejection)
{
	PipelineWindow window(2, 16);
	window.DisablePipelining();
	window.Restart();
	BOOST_CHECK_EQUAL(window.Window(), 1u);
	window.Follow(8);
	BOOST_CHECK_EQUAL(window.Window(), 1u);
}

// A server pin holds the depth at one, and lifting it lets the next Follow restore the load's depth.
BOOST_AUTO_TEST_CASE(PipelineWindow_ServerPinHoldsDepthAtOne)
{
	PipelineWindow window(2, 16);
	window.Follow(8);
	window.SetPinned(true);
	window.Follow(8);
	BOOST_CHECK_EQUAL(window.Window(), 1u);
}

BOOST_AUTO_TEST_CASE(PipelineWindow_LiftedPinRestoresDepth)
{
	PipelineWindow window(2, 16);
	window.SetPinned(true);
	window.Follow(8);
	window.SetPinned(false);
	window.Follow(8);
	BOOST_CHECK_EQUAL(window.Window(), 8u);
}

// A lone-500 pin is for the life of the connection: lifting a server pin does not undo it.
BOOST_AUTO_TEST_CASE(PipelineWindow_LiftedPinKeepsLoneRejection)
{
	PipelineWindow window(2, 16);
	window.DisablePipelining();
	window.SetPinned(true);
	window.SetPinned(false);
	window.Follow(8);
	BOOST_CHECK_EQUAL(window.Window(), 1u);
}

BOOST_AUTO_TEST_CASE(PipelineWindow_RestartKeepsServerPin)
{
	PipelineWindow window(2, 16);
	window.SetPinned(true);
	window.Restart();
	BOOST_CHECK_EQUAL(window.Window(), 1u);
}

BOOST_AUTO_TEST_SUITE_END()
