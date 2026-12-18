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

#include <chrono>
#include <limits>
#include <optional>

#include "ServerWireTiming.h"

using network::nntp::ServerWireTiming;

BOOST_AUTO_TEST_SUITE(ServerWireTimingSuite)

BOOST_AUTO_TEST_CASE(EmptyWindowIsZero)
{
	ServerWireTiming timing;
	BOOST_CHECK_EQUAL(timing.MinLatency(100), 0.0);
	BOOST_CHECK_EQUAL(timing.MeanGap(100), 0.0);
}

// Min keeps the shortest latency across seconds: a queued request reports a longer one, the idle pipe the short one.
BOOST_AUTO_TEST_CASE(MinLatencyKeepsTheShortestSample)
{
	ServerWireTiming timing;
	timing.RecordLatency(10, 0.5);
	timing.RecordLatency(11, 0.2);
	timing.RecordLatency(12, 0.9);
	BOOST_CHECK_EQUAL(timing.MinLatency(12), 0.2);
}

BOOST_AUTO_TEST_CASE(MinLatencyIgnoresInvalidSamples)
{
	ServerWireTiming timing;
	timing.RecordLatency(10, -1.0);
	timing.RecordLatency(10, std::numeric_limits<double>::quiet_NaN());
	timing.RecordLatency(10, std::numeric_limits<double>::infinity());
	BOOST_CHECK_EQUAL(timing.MinLatency(10), 0.0);
}

BOOST_AUTO_TEST_CASE(MeanGapAveragesEverySampleInTheWindow)
{
	ServerWireTiming timing;
	timing.RecordGap(10, 0.1);
	timing.RecordGap(10, 0.3);
	timing.RecordGap(12, 0.2);
	BOOST_CHECK_CLOSE(timing.MeanGap(12), 0.2, 1e-9);
}

BOOST_AUTO_TEST_CASE(MeanGapIgnoresZeroAndInvalidSamples)
{
	ServerWireTiming timing;
	timing.RecordGap(10, 0.0);
	timing.RecordGap(10, -0.5);
	timing.RecordGap(10, std::numeric_limits<double>::quiet_NaN());
	BOOST_CHECK_EQUAL(timing.MeanGap(10), 0.0);
}

// A sample is in the window for 59 seconds after its second and out of it from the 60th.
BOOST_AUTO_TEST_CASE(SamplesOlderThanTheWindowAreDropped)
{
	ServerWireTiming timing;
	timing.RecordLatency(100, 0.1);
	timing.RecordGap(100, 0.4);
	BOOST_CHECK_EQUAL(timing.MinLatency(159), 0.1);
	BOOST_CHECK_EQUAL(timing.MeanGap(159), 0.4);
	BOOST_CHECK_EQUAL(timing.MinLatency(160), 0.0);
	BOOST_CHECK_EQUAL(timing.MeanGap(160), 0.0);
}

// The slot of second 100 is reused by second 160; the old minimum must not survive the reuse.
BOOST_AUTO_TEST_CASE(ReusedSlotDoesNotKeepOldSamples)
{
	ServerWireTiming timing;
	timing.RecordLatency(100, 0.05);
	timing.RecordLatency(160, 0.4);
	BOOST_CHECK_EQUAL(timing.MinLatency(160), 0.4);
}

using network::nntp::MakeWireSample;
using network::nntp::WireTimes;

namespace
{
using Clock = std::chrono::steady_clock;
Clock::time_point At(int ms)
{
	return Clock::time_point{} + std::chrono::milliseconds(ms);
}
}

// The first body of a session has nothing queued ahead of it: its latency is the time from the request.
BOOST_AUTO_TEST_CASE(WireSampleFirstBodyIsLatencyOnly)
{
	const auto sample = MakeWireSample(WireTimes{At(0), At(0), At(50), At(60), std::nullopt, true});
	BOOST_CHECK(sample.hasLatency);
	BOOST_CHECK_CLOSE(sample.latency, 0.05, 1e-9);
	BOOST_CHECK(!sample.hasGap);
	BOOST_CHECK(!sample.idle);
}

// A status line already buffered when it is asked for: the body was queued, so the gap between the two ends is the wire time.
BOOST_AUTO_TEST_CASE(WireSampleBufferedStatusIsBusyGap)
{
	const auto sample = MakeWireSample(WireTimes{At(0), At(100), At(100), At(180), At(100)});
	BOOST_CHECK(sample.hasGap);
	BOOST_CHECK_CLOSE(sample.gap, 0.08, 1e-9);
	BOOST_CHECK(!sample.hasLatency);
	BOOST_CHECK(!sample.idle);
}

// A status line still on the wire: the pipe ran dry, and the latency starts when the wire became free.
BOOST_AUTO_TEST_CASE(WireSampleWaitedStatusIsIdle)
{
	const auto sample = MakeWireSample(WireTimes{At(90), At(100), At(150), At(200), At(100)});
	BOOST_CHECK(sample.idle);
	BOOST_CHECK(sample.hasLatency);
	BOOST_CHECK_CLOSE(sample.latency, 0.05, 1e-9);
	BOOST_CHECK(!sample.hasGap);
}

// A request sent after the previous body ended starts its latency at its own send.
BOOST_AUTO_TEST_CASE(WireSampleIdleLatencyStartsAtOwnSend)
{
	const auto sample = MakeWireSample(WireTimes{At(120), At(100), At(150), At(200), At(100)});
	BOOST_CHECK(sample.idle);
	BOOST_CHECK_CLOSE(sample.latency, 0.03, 1e-9);
}

// The predecessor was the previous body, which ended at 90 ms, and this status was already buffered when read at 100 ms.
// The old timestamp rule (status after the predecessor's end) called this idle; it is a busy gap.
BOOST_AUTO_TEST_CASE(WireSampleBufferedStatusAfterPredecessorIsBusy)
{
	const auto sample = MakeWireSample(WireTimes{At(0), At(100), At(100), At(190), At(90), false});
	BOOST_CHECK(sample.hasGap);
	BOOST_CHECK_CLOSE(sample.gap, 0.1, 1e-9);
	BOOST_CHECK(!sample.idle);
}

// The threshold is exclusive: exactly 1 ms of waiting is busy, just above it is idle.
BOOST_AUTO_TEST_CASE(WireSampleIdleThresholdBoundary)
{
	const auto atMs = WireTimes{At(0), At(100), At(101), At(110), At(90), false};
	BOOST_CHECK(!MakeWireSample(atMs).idle);
	auto justAbove = WireTimes{At(0), At(100), At(100), At(110), At(90), false};
	justAbove.statusAt += std::chrono::microseconds(1001);
	BOOST_CHECK(MakeWireSample(justAbove).idle);
}

// After a non-Ok article inside a session there is no predecessor and no session start: no latency sample.
BOOST_AUTO_TEST_CASE(WireSampleAfterNonOkArticleRecordsNoLatency)
{
	const auto sample = MakeWireSample(WireTimes{At(0), At(0), At(50), At(60), std::nullopt, false});
	BOOST_CHECK(!sample.hasLatency);
	BOOST_CHECK(!sample.hasGap);
	BOOST_CHECK(!sample.idle);
}

BOOST_AUTO_TEST_SUITE_END()
