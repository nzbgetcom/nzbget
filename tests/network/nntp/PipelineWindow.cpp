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

BOOST_AUTO_TEST_SUITE(NetworkTest)

using namespace network::nntp;

namespace
{

// Production calls Follow before each claim, so a growth is visible to the next RecordBody.
void Record(PipelineWindow& window, int latencyMs)
{
	window.Follow(window.Depth());
	window.RecordBody(std::chrono::milliseconds(latencyMs));
}

} // namespace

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

BOOST_AUTO_TEST_CASE(PipelineWindow_InitialDepthAndRequestBudgetScaleWithConnections)
{
	BOOST_CHECK_EQUAL(InitialPipelineDepth(1), 4u);
	BOOST_CHECK_EQUAL(InitialPipelineDepth(16), 4u);
	BOOST_CHECK_EQUAL(InitialPipelineDepth(32), 2u);
	BOOST_CHECK_EQUAL(InitialPipelineDepth(64), 1u);
	BOOST_CHECK_EQUAL(InitialPipelineDepth(300), 1u);
	BOOST_CHECK_EQUAL(LimitsFor(PipelineMode::Auto, 300).min, 1u);

	BOOST_CHECK_EQUAL(PipelineRequestBudget(1), 64u);
	BOOST_CHECK_EQUAL(PipelineRequestBudget(8), 64u);
	BOOST_CHECK_EQUAL(PipelineRequestBudget(16), 128u);
	BOOST_CHECK_EQUAL(PipelineRequestBudget(300), 1024u);
	BOOST_CHECK_EQUAL(PipelineConnectionCap(1), 64u);
	BOOST_CHECK_EQUAL(PipelineConnectionCap(16), 8u);
	BOOST_CHECK_EQUAL(PipelineConnectionCap(300), 3u);
}

// Follow sets the window depth; only RecordBody and RecordLoss change the adaptive depth.
BOOST_AUTO_TEST_CASE(PipelineWindow_FollowSetsDepth)
{
	PipelineWindow window(1, 16);
	window.Follow(5);
	BOOST_CHECK_EQUAL(window.Window(), 5u);
	window.Follow(3);
	BOOST_CHECK_EQUAL(window.Window(), 3u);
}

BOOST_AUTO_TEST_CASE(PipelineWindow_ZeroBoundsClampToOne)
{
	PipelineWindow window(0, 0);
	BOOST_CHECK_EQUAL(window.Window(), 1u);
	window.Follow(5);
	BOOST_CHECK_EQUAL(window.Window(), 1u);
}

BOOST_AUTO_TEST_CASE(PipelineWindow_AdaptiveDepthStartsAtMinimum)
{
	PipelineWindow window(2, 16);
	BOOST_CHECK_EQUAL(window.Depth(), 2u);
}

// Latency at the baseline means the server is not queuing: a full window grows the depth by one per body.
BOOST_AUTO_TEST_CASE(PipelineWindow_FlatLatencyGrowsByOne)
{
	PipelineWindow window(4, MAX_PIPELINE_DEPTH);
	Record(window, 10);
	BOOST_CHECK_EQUAL(window.Depth(), 5u);
	Record(window, 10);
	BOOST_CHECK_EQUAL(window.Depth(), 6u);
	Record(window, 12);
	BOOST_CHECK_EQUAL(window.Depth(), 7u);
}

BOOST_AUTO_TEST_CASE(PipelineWindow_FlatLatencyReachesMaximum)
{
	PipelineWindow window(4, MAX_PIPELINE_DEPTH);
	for (int i = 0; i < 40; ++i)
	{
		Record(window, 10);
	}
	BOOST_CHECK_EQUAL(window.Depth(), MAX_PIPELINE_DEPTH);
}

// Latency between the flat and the queuing limit holds the depth.
BOOST_AUTO_TEST_CASE(PipelineWindow_LatencyBetweenLimitsHoldsDepth)
{
	PipelineWindow window(4, MAX_PIPELINE_DEPTH);
	Record(window, 100);
	BOOST_REQUIRE_EQUAL(window.Depth(), 5u);
	Record(window, 150);
	BOOST_CHECK_EQUAL(window.Depth(), 5u);
}

// Latency well above the baseline means the server queues our requests: the depth halves.
BOOST_AUTO_TEST_CASE(PipelineWindow_InflatedLatencyHalvesDepth)
{
	PipelineWindow window(2, MAX_PIPELINE_DEPTH);
	for (int i = 0; i < 6; ++i)
	{
		Record(window, 100);
	}
	BOOST_REQUIRE_EQUAL(window.Depth(), 8u);
	Record(window, 300);
	BOOST_CHECK_EQUAL(window.Depth(), 4u);
}

// The halving stops at the minimum.
BOOST_AUTO_TEST_CASE(PipelineWindow_InflatedLatencyStopsAtMinimum)
{
	PipelineWindow window(4, MAX_PIPELINE_DEPTH);
	Record(window, 100);
	Record(window, 300);
	BOOST_CHECK_EQUAL(window.Depth(), 4u);
}

// The baseline is the lowest latency of the session, so a faster body lowers the limits.
BOOST_AUTO_TEST_CASE(PipelineWindow_BaselineIsLowestLatency)
{
	PipelineWindow window(4, MAX_PIPELINE_DEPTH);
	Record(window, 100);
	BOOST_REQUIRE_EQUAL(window.Depth(), 5u);
	Record(window, 50);
	BOOST_REQUIRE_EQUAL(window.Depth(), 6u);
	Record(window, 120);
	BOOST_CHECK_EQUAL(window.Depth(), 4u);
}

// A few milliseconds of jitter on a fast link is not queuing.
BOOST_AUTO_TEST_CASE(PipelineWindow_FastLinkJitterIsNotQueuing)
{
	PipelineWindow window(4, MAX_PIPELINE_DEPTH);
	Record(window, 1);
	BOOST_REQUIRE_EQUAL(window.Depth(), 5u);
	Record(window, 5);
	BOOST_CHECK_EQUAL(window.Depth(), 6u);
}

// A tail or request-budget clamp must not teach a depth above the effective window.
BOOST_AUTO_TEST_CASE(PipelineWindow_ClampedWindowDoesNotGrowDepth)
{
	PipelineWindow window(4, MAX_PIPELINE_DEPTH);
	window.Follow(2);
	window.RecordBody(std::chrono::milliseconds(10));
	BOOST_CHECK_EQUAL(window.Depth(), 4u);
	Record(window, 10);
	BOOST_CHECK_EQUAL(window.Depth(), 5u);
}

// A session that lost requests in flight halves the depth, down to the minimum.
BOOST_AUTO_TEST_CASE(PipelineWindow_LossHalvesDepthToMinimum)
{
	PipelineWindow window(2, MAX_PIPELINE_DEPTH);
	for (int i = 0; i < 6; ++i)
	{
		Record(window, 10);
	}
	BOOST_REQUIRE_EQUAL(window.Depth(), 8u);
	window.RecordLoss();
	BOOST_CHECK_EQUAL(window.Depth(), 4u);
	window.RecordLoss();
	BOOST_CHECK_EQUAL(window.Depth(), 2u);
	window.RecordLoss();
	BOOST_CHECK_EQUAL(window.Depth(), 2u);
}

BOOST_AUTO_TEST_CASE(PipelineWindow_SequentialModeNeverGrows)
{
	ConnectionSlot slot(LimitsFor(PipelineMode::Sequential));
	for (int i = 0; i < 3; ++i)
	{
		slot.Pipeline().RecordBody(std::chrono::milliseconds(10));
	}
	BOOST_CHECK_EQUAL(slot.Pipeline().Depth(), 1u);
	BOOST_CHECK_EQUAL(slot.Pipeline().Window(), 1u);
}

BOOST_AUTO_TEST_CASE(PipelineWindow_PinnedWindowDoesNotGrow)
{
	PipelineWindow window(2, 16);
	window.SetPinned(true);
	Record(window, 10);
	BOOST_CHECK_EQUAL(window.Depth(), 2u);
	window.SetPinned(false);
	Record(window, 10);
	BOOST_CHECK_EQUAL(window.Depth(), 3u);
}

// A new session starts the adaptive depth over at the minimum, and its baseline is measured afresh.
BOOST_AUTO_TEST_CASE(PipelineWindow_RestartResetsAdaptiveDepthAndBaseline)
{
	PipelineWindow window(2, 16);
	Record(window, 100);
	BOOST_REQUIRE_EQUAL(window.Depth(), 3u);
	window.Restart();
	BOOST_CHECK_EQUAL(window.Depth(), 2u);
	BOOST_CHECK_EQUAL(window.Window(), 2u);
	Record(window, 300);
	BOOST_CHECK_EQUAL(window.Depth(), 3u);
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

BOOST_AUTO_TEST_CASE(PipelineWindow_RestartKeepsServerPin)
{
	PipelineWindow window(2, 16);
	window.SetPinned(true);
	window.Restart();
	BOOST_CHECK_EQUAL(window.Window(), 1u);
}

// A file's tail may shrink below the normal minimum so connections can share the last queued articles.
BOOST_AUTO_TEST_CASE(PipelineWindow_FollowClampsToOneAndMaximum)
{
	const PipelineLimits limits = LimitsFor(PipelineMode::Auto);
	PipelineWindow window(limits.min, limits.max);
	window.Follow(2);
	BOOST_CHECK_EQUAL(window.Window(), 2u);
	window.Follow(0);
	BOOST_CHECK_EQUAL(window.Window(), 1u);
	window.Follow(100);
	BOOST_CHECK_EQUAL(window.Window(), MAX_PIPELINE_DEPTH);
}

BOOST_AUTO_TEST_CASE(PipelineWindow_FollowHonoursPinAndRestart)
{
	const PipelineLimits limits = LimitsFor(PipelineMode::Auto);
	PipelineWindow window(limits.min, limits.max);
	window.Follow(3);
	window.SetPinned(true);
	window.Follow(8);
	BOOST_CHECK_EQUAL(window.Window(), 1u);
	window.SetPinned(false);
	window.Follow(3);
	BOOST_CHECK_EQUAL(window.Window(), 3u);
	window.Restart();
	BOOST_CHECK_EQUAL(window.Window(), DEFAULT_PIPELINE_DEPTH);
}

BOOST_AUTO_TEST_SUITE_END()
