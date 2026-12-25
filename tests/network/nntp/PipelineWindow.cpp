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

using namespace network::nntp;
using namespace std::chrono_literals;

BOOST_AUTO_TEST_SUITE(NetworkTest)

BOOST_AUTO_TEST_CASE(PipelineWindow_StartsAtMinimum)
{
	PipelineWindow window(WindowBounds{2, 16});
	BOOST_CHECK_EQUAL(window.Window(), 2u);
}

// Auto and Pipelined start at the connection-aware baseline; only Sequential is fixed at one.
BOOST_AUTO_TEST_CASE(PipelineWindow_AutoAndPipelinedStartAtBaseline)
{
	ConnectionSlot autoSlot(LimitsFor(PipelineMode::Auto));
	BOOST_CHECK_EQUAL(autoSlot.Pipeline().Window(), 4u);
	ConnectionSlot pipelinedSlot(LimitsFor(PipelineMode::Pipelined));
	BOOST_CHECK_EQUAL(pipelinedSlot.Pipeline().Window(), 4u);
	BOOST_CHECK_EQUAL(LimitsFor(PipelineMode::Sequential).min, 1u);
	BOOST_CHECK_EQUAL(LimitsFor(PipelineMode::Sequential).max, 1u);
}

// The baseline is shared across a server's connections, but Auto/Pipelined never collapse below two.
BOOST_AUTO_TEST_CASE(PipelineWindow_InitialDepthScalesWithConnections)
{
	BOOST_CHECK_EQUAL(InitialPipelineDepth(1), 4u);
	BOOST_CHECK_EQUAL(InitialPipelineDepth(16), 4u);
	BOOST_CHECK_EQUAL(InitialPipelineDepth(32), 2u);
	BOOST_CHECK_EQUAL(InitialPipelineDepth(64), 2u);
	BOOST_CHECK_EQUAL(InitialPipelineDepth(300), 2u);
	const PipelineLimits auto16 = LimitsFor(PipelineMode::Auto, 16);
	BOOST_CHECK_EQUAL(auto16.min, 4u);
	BOOST_CHECK_EQUAL(auto16.max, MAX_PIPELINE_DEPTH);
	BOOST_CHECK_EQUAL(LimitsFor(PipelineMode::Pipelined, 64).min, 2u);
}

// The hard Auto/Pipelined safety floor keeps a slow link above one request; only tail spreading may follow one.
BOOST_AUTO_TEST_CASE(PipelineWindow_AutoSlowConnectionStopsAtSafetyFloor)
{
	const PipelineLimits limits = LimitsFor(PipelineMode::Auto, 64);
	PipelineWindow window(WindowBounds{limits.min, limits.max});
	window.RecordBody(20070ms, 20000ms);
	BOOST_CHECK_EQUAL(window.Target(), 2u);
	BOOST_CHECK_EQUAL(window.Depth(), 2u);
	window.Follow(PipelineDepth{1});
	BOOST_CHECK_EQUAL(window.Window(), 1u);
}

BOOST_AUTO_TEST_CASE(PipelineWindow_RequestBudgetScalesWithConnections)
{
	BOOST_CHECK_EQUAL(PipelineRequestBudget(1), 64u);
	BOOST_CHECK_EQUAL(PipelineRequestBudget(8), 64u);
	BOOST_CHECK_EQUAL(PipelineRequestBudget(16), 128u);
	BOOST_CHECK_EQUAL(PipelineRequestBudget(300), 1024u);
	BOOST_CHECK_EQUAL(PipelineConnectionCap(1).value, 64u);
	BOOST_CHECK_EQUAL(PipelineConnectionCap(16).value, 8u);
	BOOST_CHECK_EQUAL(PipelineConnectionCap(300).value, 3u);
}

// Follow sets the window depth; only RecordBody moves the adaptive depth.
BOOST_AUTO_TEST_CASE(PipelineWindow_FollowSetsDepth)
{
	PipelineWindow window(WindowBounds{1, 16});
	window.Follow(PipelineDepth{5});
	BOOST_CHECK_EQUAL(window.Window(), 5u);
	window.Follow(PipelineDepth{3});
	BOOST_CHECK_EQUAL(window.Window(), 3u);
}

BOOST_AUTO_TEST_CASE(PipelineWindow_ZeroBoundsClampToOne)
{
	PipelineWindow window(WindowBounds{0, 0});
	BOOST_CHECK_EQUAL(window.Window(), 1u);
	window.Follow(PipelineDepth{5});
	BOOST_CHECK_EQUAL(window.Window(), 1u);
}

BOOST_AUTO_TEST_CASE(PipelineWindow_AdaptiveDepthStartsAtMinimum)
{
	PipelineWindow window(WindowBounds{2, 16});
	BOOST_CHECK_EQUAL(window.Depth(), 2u);
	BOOST_CHECK_EQUAL(window.Target(), 2u);
}

// Target is ceil((1 - 3%) * round / body): 386 ms round trip with 320 ms transfer needs two requests in flight.
BOOST_AUTO_TEST_CASE(PipelineWindow_TargetIsBandwidthDelayProduct)
{
	PipelineWindow mid(WindowBounds{1, MAX_PIPELINE_DEPTH});
	mid.RecordBody(386ms, 320ms);
	BOOST_CHECK_EQUAL(mid.Target(), 2u);

	PipelineWindow huge(WindowBounds{1, MAX_PIPELINE_DEPTH});
	huge.RecordBody(1200ms, 200ms);
	BOOST_CHECK_EQUAL(huge.Target(), 6u);
}

// A slow connection's round is its transfer plus a few milliseconds: one request keeps it as busy as it can be.
BOOST_AUTO_TEST_CASE(PipelineWindow_SlowConnectionTargetsOneRequest)
{
	PipelineWindow window(WindowBounds{1, MAX_PIPELINE_DEPTH});
	window.RecordBody(20070ms, 20000ms);
	BOOST_CHECK_EQUAL(window.Target(), 1u);
	window.Follow(PipelineDepth{window.Depth()});
	window.RecordBody(20070ms, 20000ms);
	BOOST_CHECK_EQUAL(window.Depth(), 1u);
}

// Growth is by a factor of four toward the target, never past it.
BOOST_AUTO_TEST_CASE(PipelineWindow_GrowsByFourTowardTarget)
{
	PipelineWindow window(WindowBounds{1, MAX_PIPELINE_DEPTH});
	window.RecordBody(1200ms, 200ms);
	BOOST_CHECK_EQUAL(window.Depth(), 4u);
	window.Follow(PipelineDepth{window.Depth()});
	window.RecordBody(1200ms, 200ms);
	BOOST_CHECK_EQUAL(window.Depth(), 6u);
}

// Above the target the depth snaps down to it in one body: queueing past the target only delays articles.
BOOST_AUTO_TEST_CASE(PipelineWindow_SnapsToTargetFromAbove)
{
	PipelineWindow window(WindowBounds{1, MAX_PIPELINE_DEPTH});
	window.RecordBody(100000ms, 1ms);
	window.Follow(PipelineDepth{window.Depth()});
	window.RecordBody(100000ms, 1ms);
	window.Follow(PipelineDepth{window.Depth()});
	window.RecordBody(100000ms, 1ms);
	BOOST_REQUIRE_EQUAL(window.Depth(), MAX_PIPELINE_DEPTH);

	window.Follow(PipelineDepth{window.Depth()});
	window.RecordBody(386ms, 320ms);
	BOOST_CHECK_EQUAL(window.Depth(), window.Target());
	BOOST_CHECK_LT(window.Depth(), MAX_PIPELINE_DEPTH);
}

// A new session starts at the safety floor, so its first body cannot overshoot a short pipe.
BOOST_AUTO_TEST_CASE(PipelineWindow_RestartStartsAtFloorNotMinimum)
{
	PipelineWindow window(WindowBounds{4, MAX_PIPELINE_DEPTH});
	window.Restart();
	BOOST_CHECK_EQUAL(window.Depth(), MIN_PIPELINE_DEPTH);
	BOOST_CHECK_EQUAL(window.Window(), 4u);
}

// A tail or request-budget clamp holds the depth: the samples are kept, the depth is not moved.
BOOST_AUTO_TEST_CASE(PipelineWindow_ClampedWindowHoldsDepth)
{
	PipelineWindow window(WindowBounds{1, MAX_PIPELINE_DEPTH});
	window.RecordBody(100000ms, 1ms);
	BOOST_REQUIRE_EQUAL(window.Depth(), 4u);
	window.Follow(PipelineDepth{2});
	window.RecordBody(100000ms, 1ms);
	BOOST_CHECK_EQUAL(window.Depth(), 4u);
}

BOOST_AUTO_TEST_CASE(PipelineWindow_SequentialModeNeverGrows)
{
	ConnectionSlot slot(LimitsFor(PipelineMode::Sequential));
	slot.Pipeline().RecordBody(1200ms, 200ms);
	BOOST_CHECK_EQUAL(slot.Pipeline().Depth(), 1u);
	BOOST_CHECK_EQUAL(slot.Pipeline().Window(), 1u);
}

BOOST_AUTO_TEST_CASE(PipelineWindow_PinnedWindowDoesNotGrow)
{
	PipelineWindow window(WindowBounds{1, 16});
	window.SetPinned(true);
	window.RecordBody(1200ms, 200ms);
	BOOST_CHECK_EQUAL(window.Depth(), 1u);
	window.SetPinned(false);
	window.RecordBody(1200ms, 200ms);
	BOOST_CHECK_EQUAL(window.Depth(), 4u);
}

// The connection cap is a limit on the depth: it applies at once, and it bounds the target.
BOOST_AUTO_TEST_CASE(PipelineWindow_LimitCapsDepthAtOnce)
{
	PipelineWindow window(WindowBounds{1, MAX_PIPELINE_DEPTH});
	window.RecordBody(1200ms, 200ms);
	window.Follow(PipelineDepth{window.Depth()});
	window.RecordBody(1200ms, 200ms);
	BOOST_REQUIRE_EQUAL(window.Depth(), 6u);

	window.SetLimit(PipelineCap{2});
	BOOST_CHECK_EQUAL(window.Depth(), 2u);
	BOOST_CHECK_EQUAL(window.Target(), 2u);
	window.Follow(PipelineDepth{6});
	BOOST_CHECK_EQUAL(window.Window(), 2u);
}

BOOST_AUTO_TEST_CASE(PipelineWindow_LimitRaiseLetsDepthGrow)
{
	PipelineWindow window(WindowBounds{1, MAX_PIPELINE_DEPTH});
	window.SetLimit(PipelineCap{2});
	window.RecordBody(1200ms, 200ms);
	BOOST_REQUIRE_EQUAL(window.Depth(), 2u);

	window.SetLimit(PipelineCap{MAX_PIPELINE_DEPTH});
	window.Follow(PipelineDepth{window.Depth()});
	window.RecordBody(1200ms, 200ms);
	BOOST_CHECK_EQUAL(window.Depth(), 6u);
}

// Connections rising from 1 to 16 cut the cap from 32 to 8, and the depth follows at once.
BOOST_AUTO_TEST_CASE(PipelineWindow_ConnectionsRiseShrinkDepth)
{
	PipelineWindow window(WindowBounds{1, MAX_PIPELINE_DEPTH});
	window.RecordBody(100000ms, 1ms);
	window.Follow(PipelineDepth{window.Depth()});
	window.RecordBody(100000ms, 1ms);
	window.Follow(PipelineDepth{window.Depth()});
	window.RecordBody(100000ms, 1ms);
	BOOST_REQUIRE_EQUAL(window.Depth(), MAX_PIPELINE_DEPTH);

	window.SetLimit(PipelineConnectionCap(16));
	BOOST_CHECK_EQUAL(window.Depth(), 8u);
	window.Follow(PipelineDepth{MAX_PIPELINE_DEPTH});
	BOOST_CHECK_EQUAL(window.Window(), 8u);
}

// A limit that is lifted (connections fall back to one) lets the depth grow again.
BOOST_AUTO_TEST_CASE(PipelineWindow_ConnectionsFallGrowDepth)
{
	PipelineWindow window(WindowBounds{1, MAX_PIPELINE_DEPTH});
	window.SetLimit(PipelineConnectionCap(16));
	window.RecordBody(100000ms, 1ms);
	BOOST_REQUIRE_EQUAL(window.Depth(), 4u);

	window.SetLimit(PipelineConnectionCap(1));
	window.Follow(PipelineDepth{window.Depth()});
	window.RecordBody(100000ms, 1ms);
	BOOST_REQUIRE_EQUAL(window.Depth(), 16u);
	window.Follow(PipelineDepth{window.Depth()});
	window.RecordBody(100000ms, 1ms);
	BOOST_CHECK_EQUAL(window.Depth(), MAX_PIPELINE_DEPTH);
}

// A body that waited behind queued transfers has their measured body-busy time taken out of its round trip.
BOOST_AUTO_TEST_CASE(PipelineWindow_RoundTripExcludesQueuedTransfers)
{
	PipelineWindow window(WindowBounds{1, MAX_PIPELINE_DEPTH});
	window.RecordBody(1000ms, 200ms, 800ms);
	BOOST_CHECK_EQUAL(window.RoundUs(), 200000u);
}

// The subtraction uses the measured time ahead, not one current body time per request ahead.
BOOST_AUTO_TEST_CASE(PipelineWindow_RoundTripSubtractsActualAheadDuration)
{
	PipelineWindow window(WindowBounds{1, MAX_PIPELINE_DEPTH});
	window.RecordBody(1000ms, 200ms, 300ms);
	BOOST_CHECK_EQUAL(window.RoundUs(), 700000u);
}

// The queue estimate can never push the round below one transfer.
BOOST_AUTO_TEST_CASE(PipelineWindow_RoundTripNeverBelowTransfer)
{
	PipelineWindow window(WindowBounds{1, MAX_PIPELINE_DEPTH});
	window.RecordBody(300ms, 200ms, 800ms);
	BOOST_CHECK_EQUAL(window.RoundUs(), 200000u);
}

// A round trip that rose (VPN on) shows in the next body, and the depth grows to the new target.
BOOST_AUTO_TEST_CASE(PipelineWindow_RoundTripRiseSeenByNextBody)
{
	PipelineWindow window(WindowBounds{1, MAX_PIPELINE_DEPTH});
	window.RecordBody(386ms, 320ms);
	BOOST_REQUIRE_EQUAL(window.Depth(), 2u);

	window.Follow(PipelineDepth{window.Depth()});
	window.RecordBody(1500ms, 320ms, 320ms);
	BOOST_CHECK_EQUAL(window.RoundUs(), 1180000u);
	BOOST_CHECK_EQUAL(window.Target(), 4u);
	BOOST_CHECK_EQUAL(window.Depth(), 4u);
}

// A round trip that fell (VPN off) shows in the next body, and the depth halves toward the new target.
BOOST_AUTO_TEST_CASE(PipelineWindow_RoundTripFallSeenByNextBody)
{
	PipelineWindow window(WindowBounds{1, MAX_PIPELINE_DEPTH});
	window.RecordBody(1200ms, 320ms);
	BOOST_REQUIRE_EQUAL(window.Depth(), 4u);

	window.Follow(PipelineDepth{window.Depth()});
	window.RecordBody(706ms, 320ms, 320ms);
	BOOST_CHECK_EQUAL(window.RoundUs(), 386000u);
	BOOST_CHECK_EQUAL(window.Target(), 2u);
	BOOST_CHECK_EQUAL(window.Depth(), 2u);
}

BOOST_AUTO_TEST_CASE(PipelineWindow_PipelinedFollowsUpToMaximum)
{
	ConnectionSlot slot(LimitsFor(PipelineMode::Pipelined));
	slot.Pipeline().Follow(PipelineDepth{100});
	BOOST_CHECK_EQUAL(slot.Pipeline().Window(), MAX_PIPELINE_DEPTH);
}

// A new session starts the depth over at the minimum and forgets the measured round and transfer times.
BOOST_AUTO_TEST_CASE(PipelineWindow_RestartForgetsMeasurements)
{
	PipelineWindow window(WindowBounds{1, 16});
	window.RecordBody(386ms, 320ms);
	BOOST_REQUIRE_EQUAL(window.Depth(), 2u);
	window.Restart();
	BOOST_CHECK_EQUAL(window.Depth(), 1u);
	BOOST_CHECK_EQUAL(window.Window(), 1u);
	BOOST_CHECK_EQUAL(window.RoundUs(), 0u);
	BOOST_CHECK_EQUAL(window.BodyUs(), 0u);
	BOOST_CHECK_EQUAL(window.Target(), 1u);
}

BOOST_AUTO_TEST_CASE(PipelineWindow_RestartReturnsToMinimum)
{
	PipelineWindow window(WindowBounds{2, 16});
	window.Follow(PipelineDepth{10});
	window.Restart();
	BOOST_CHECK_EQUAL(window.Window(), 2u);
}

// A server pin holds the depth at one, and lifting it lets the next Follow restore the load's depth.
BOOST_AUTO_TEST_CASE(PipelineWindow_ServerPinHoldsDepthAtOne)
{
	PipelineWindow window(WindowBounds{2, 16});
	window.Follow(PipelineDepth{8});
	window.SetPinned(true);
	window.Follow(PipelineDepth{8});
	BOOST_CHECK_EQUAL(window.Window(), 1u);
}

BOOST_AUTO_TEST_CASE(PipelineWindow_LiftedPinRestoresDepth)
{
	PipelineWindow window(WindowBounds{2, 16});
	window.SetPinned(true);
	window.Follow(PipelineDepth{8});
	window.SetPinned(false);
	window.Follow(PipelineDepth{8});
	BOOST_CHECK_EQUAL(window.Window(), 8u);
}

BOOST_AUTO_TEST_CASE(PipelineWindow_RestartKeepsServerPin)
{
	PipelineWindow window(WindowBounds{2, 16});
	window.SetPinned(true);
	window.Restart();
	BOOST_CHECK_EQUAL(window.Window(), 1u);
}

// A file's tail may shrink below the normal minimum so connections can share the last queued articles.
BOOST_AUTO_TEST_CASE(PipelineWindow_FollowClampsToOneAndMaximum)
{
	const PipelineLimits limits = LimitsFor(PipelineMode::Auto);
	PipelineWindow window(WindowBounds{limits.min, limits.max});
	window.Follow(PipelineDepth{2});
	BOOST_CHECK_EQUAL(window.Window(), 2u);
	window.Follow(PipelineDepth{0});
	BOOST_CHECK_EQUAL(window.Window(), 1u);
	window.Follow(PipelineDepth{100});
	BOOST_CHECK_EQUAL(window.Window(), MAX_PIPELINE_DEPTH);
}

BOOST_AUTO_TEST_CASE(PipelineWindow_FollowHonoursPinAndRestart)
{
	const PipelineLimits limits = LimitsFor(PipelineMode::Auto);
	PipelineWindow window(WindowBounds{limits.min, limits.max});
	window.Follow(PipelineDepth{3});
	window.SetPinned(true);
	window.Follow(PipelineDepth{8});
	BOOST_CHECK_EQUAL(window.Window(), 1u);
	window.SetPinned(false);
	window.Follow(PipelineDepth{3});
	BOOST_CHECK_EQUAL(window.Window(), 3u);
	window.Restart();
	BOOST_CHECK_EQUAL(window.Window(), limits.min);
}

// The first bodies are averaged plainly, so one early outlier cannot pull the average away for many bodies.
BOOST_AUTO_TEST_CASE(PipelineWindow_WarmupAveragesFirstBodies)
{
	PipelineWindow window(WindowBounds{1, MAX_PIPELINE_DEPTH});
	window.RecordBody(1000ms, 100ms);
	window.RecordBody(1000ms, 300ms);
	BOOST_CHECK_EQUAL(window.BodyUs(), 200000u);
}

// After eight bodies the average is a moving one: the newest body weighs a quarter.
BOOST_AUTO_TEST_CASE(PipelineWindow_BodyAverageMovesAfterWarmup)
{
	PipelineWindow window(WindowBounds{1, MAX_PIPELINE_DEPTH});
	for (int i = 0; i < 8; ++i)
	{
		window.RecordBody(1000ms, 100ms);
	}
	window.RecordBody(1000ms, 300ms);
	BOOST_CHECK_EQUAL(window.BodyUs(), 150000u);
}

// Warmup grows the depth by a factor of four toward the target; after it, the depth grows by one per body.
BOOST_AUTO_TEST_CASE(PipelineWindow_GrowthIsOneAfterWarmup)
{
	PipelineWindow window(WindowBounds{1, MAX_PIPELINE_DEPTH});
	for (int i = 0; i < 8; ++i)
	{
		window.Follow(PipelineDepth{window.Depth()});
		window.RecordBody(40ms, 10ms);
	}
	BOOST_REQUIRE_EQUAL(window.Depth(), 4u);
	window.Follow(PipelineDepth{window.Depth()});
	window.RecordBody(10000ms, 10ms);
	BOOST_CHECK_EQUAL(window.Depth(), 5u);
}

// Idle reuse forgets the measured round and transfer times but keeps the learned depth; the next body relearns them.
BOOST_AUTO_TEST_CASE(PipelineWindow_InvalidatePathKeepsDepthRelearnsBodyTime)
{
	PipelineWindow window(WindowBounds{1, MAX_PIPELINE_DEPTH});
	window.RecordBody(1200ms, 200ms);
	BOOST_REQUIRE_EQUAL(window.Depth(), 4u);
	window.InvalidatePath();
	BOOST_CHECK_EQUAL(window.Depth(), 4u);
	BOOST_CHECK_EQUAL(window.RoundUs(), 0u);
	BOOST_CHECK_EQUAL(window.BodyUs(), 0u);
	window.Follow(PipelineDepth{window.Depth()});
	window.RecordBody(1000ms, 100ms);
	BOOST_CHECK_EQUAL(window.BodyUs(), 100000u);
}

// A new session restarts the body average too, instead of blending in the previous session's bodies.
BOOST_AUTO_TEST_CASE(PipelineWindow_RestartRestartsBodyAverage)
{
	PipelineWindow window(WindowBounds{1, MAX_PIPELINE_DEPTH});
	window.RecordBody(1000ms, 100ms);
	window.Restart();
	window.RecordBody(1000ms, 300ms);
	BOOST_CHECK_EQUAL(window.BodyUs(), 300000u);
}

BOOST_AUTO_TEST_CASE(PipelineWindow_FasterBodyLowersAverageWithoutWrap)
{
	PipelineWindow window(WindowBounds{1, MAX_PIPELINE_DEPTH});
	for (int i = 0; i < 9; ++i)
	{
		window.RecordBody(1200ms, 200ms);
	}
	window.RecordBody(1200ms, 100ms);
	BOOST_CHECK_EQUAL(window.BodyUs(), 175000u);
}

BOOST_AUTO_TEST_CASE(PipelineWindow_QueuedBodyTimeLongerThanRoundDoesNotWrap)
{
	PipelineWindow window(WindowBounds{1, MAX_PIPELINE_DEPTH});
	window.RecordBody(100ms, 200ms, 300ms);
	BOOST_CHECK_EQUAL(window.RoundUs(), window.BodyUs());
}

BOOST_AUTO_TEST_SUITE_END()
