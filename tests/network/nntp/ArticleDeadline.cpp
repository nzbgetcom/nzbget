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
#include <optional>
#include <thread>

#include "ArticleDeadline.h"

BOOST_AUTO_TEST_SUITE(ArticleDeadlineSuite)

using namespace network::nntp;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

namespace
{

/// Records every cap the deadline publishes, in order.
struct CapRecorder
{
	std::optional<Clock::time_point> last;
	int calls{0};

	ArticleDeadline::PublishCap Callback()
	{
		return [this](std::optional<Clock::time_point> cap)
		{
			last = cap;
			++calls;
		};
	}
};

} // namespace

BOOST_AUTO_TEST_CASE(ArticleDeadline_StartPublishesEndOfBudget)
{
	CapRecorder recorder;
	ArticleDeadline deadline(recorder.Callback());

	const auto before = Clock::now();
	deadline.Start(100ms);

	BOOST_REQUIRE(recorder.last.has_value());
	BOOST_CHECK(*recorder.last >= before + 100ms);
	BOOST_CHECK(*recorder.last <= Clock::now() + 100ms);
}

BOOST_AUTO_TEST_CASE(ArticleDeadline_ExpiresAfterBudget)
{
	CapRecorder recorder;
	ArticleDeadline deadline(recorder.Callback());

	deadline.Start(300ms);
	BOOST_CHECK(!deadline.Expired());
	std::this_thread::sleep_for(400ms);

	BOOST_CHECK(deadline.Expired());
	BOOST_CHECK(deadline.Expired()); // stays expired
}

BOOST_AUTO_TEST_CASE(ArticleDeadline_PauseWithdrawsCapAndStopsClock)
{
	CapRecorder recorder;
	ArticleDeadline deadline(recorder.Callback());

	deadline.Start(300ms);
	deadline.Pause();
	BOOST_CHECK(!recorder.last.has_value());
	std::this_thread::sleep_for(400ms);

	BOOST_CHECK(!deadline.Expired());
}

BOOST_AUTO_TEST_CASE(ArticleDeadline_ResumeContinuesWithTheBudgetLeft)
{
	CapRecorder recorder;
	ArticleDeadline deadline(recorder.Callback());

	// 1 s budget: 200 ms running, a 300 ms pause, 400 ms running (600 ms used, 400 ms left), then 700 ms more.
	deadline.Start(1000ms);
	std::this_thread::sleep_for(200ms);
	deadline.Pause();
	std::this_thread::sleep_for(300ms);
	deadline.Resume();
	std::this_thread::sleep_for(400ms);
	BOOST_CHECK(!deadline.Expired());

	std::this_thread::sleep_for(700ms);
	BOOST_CHECK(deadline.Expired());
}

BOOST_AUTO_TEST_CASE(ArticleDeadline_PauseResumeChurnKeepsTheBudget)
{
	CapRecorder recorder;
	ArticleDeadline deadline(recorder.Callback());

	deadline.Start(10s);
	for (int i = 0; i < 1000; ++i)
	{
		deadline.Pause();
		deadline.Resume();
	}

	BOOST_CHECK(!deadline.Expired());
	BOOST_CHECK_EQUAL(recorder.calls, 1 + 2 * 1000);
	BOOST_REQUIRE(recorder.last.has_value());
}

BOOST_AUTO_TEST_CASE(ArticleDeadline_StopWithdrawsCap)
{
	CapRecorder recorder;
	ArticleDeadline deadline(recorder.Callback());

	deadline.Start(300ms);
	deadline.Stop();

	BOOST_CHECK(!recorder.last.has_value());
	std::this_thread::sleep_for(400ms);
	BOOST_CHECK(!deadline.Expired());
}

BOOST_AUTO_TEST_CASE(ArticleDeadline_DestructorWithdrawsCap)
{
	CapRecorder recorder;
	{
		ArticleDeadline deadline(recorder.Callback());
		deadline.Start(10s);
	}

	BOOST_CHECK(!recorder.last.has_value());
}

BOOST_AUTO_TEST_CASE(ArticleDeadline_ZeroBudgetMeansNoLimit)
{
	CapRecorder recorder;
	ArticleDeadline deadline(recorder.Callback());

	deadline.Start(0ms);

	BOOST_CHECK(!recorder.last.has_value());
	BOOST_CHECK(!deadline.Expired());
}

BOOST_AUTO_TEST_CASE(ArticleDeadline_RestartWithZeroBudgetClearsEarlierCap)
{
	CapRecorder recorder;
	ArticleDeadline deadline(recorder.Callback());

	deadline.Start(10s);
	deadline.Start(0ms);

	BOOST_CHECK(!recorder.last.has_value());
}

BOOST_AUTO_TEST_CASE(ArticleDeadline_HugeBudgetDoesNotOverflow)
{
	CapRecorder recorder;
	ArticleDeadline deadline(recorder.Callback());

	// ArticleTimeout is an int of seconds: the largest value a config can give.
	deadline.Start(std::chrono::seconds{INT32_MAX});

	BOOST_REQUIRE(recorder.last.has_value());
	BOOST_CHECK(*recorder.last > Clock::now());
	BOOST_CHECK(!deadline.Expired());
}

BOOST_AUTO_TEST_SUITE_END()
