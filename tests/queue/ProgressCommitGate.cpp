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

#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

#include "ProgressCommitGate.h"

BOOST_AUTO_TEST_SUITE(ProgressCommitGateSuite)

BOOST_AUTO_TEST_CASE(NoOverlapBetweenCommits)
{
	ProgressCommitGate gate;
	std::atomic<int> active{0};
	std::atomic<bool> overlap{false};
	std::atomic<int> admitted{0};

	std::vector<std::thread> threads;
	for (int t = 0; t < 4; ++t)
	{
		threads.emplace_back(
			[&]
			{
				for (int i = 0; i < 2000; ++i)
				{
					if (gate.TryBegin())
					{
						admitted.fetch_add(1);
						if (active.fetch_add(1) != 0)
						{
							overlap = true;
						}
						std::this_thread::yield();
						active.fetch_sub(1);
						gate.End();
					}
				}
			});
	}
	for (auto& thread : threads)
	{
		thread.join();
	}

	BOOST_CHECK(!overlap);
	// The first attempt on an idle gate is always admitted; a gate that never admits would pass the check above.
	BOOST_CHECK_GT(admitted.load(), 0);
}

BOOST_AUTO_TEST_CASE(SaveDuringCommitIsReportedOnceByEnd)
{
	ProgressCommitGate gate;

	BOOST_CHECK(gate.TryBegin());
	BOOST_CHECK(!gate.TryBegin());
	BOOST_CHECK(gate.End());

	BOOST_CHECK(gate.TryBegin());
	BOOST_CHECK(!gate.End());
}

BOOST_AUTO_TEST_CASE(FinishedCommitDoesNotBlockTheNextOne)
{
	ProgressCommitGate gate;

	BOOST_CHECK(gate.TryBegin());
	BOOST_CHECK(!gate.End());
	BOOST_CHECK(gate.TryBegin());
	BOOST_CHECK(!gate.End());
}

BOOST_AUTO_TEST_CASE(WaitIdleReturnsAtOnceWhenIdle)
{
	ProgressCommitGate gate;

	gate.WaitIdle();

	BOOST_CHECK(gate.TryBegin());
	gate.End();
}

BOOST_AUTO_TEST_CASE(WaitIdleBlocksUntilCommitEnds)
{
	ProgressCommitGate gate;
	std::atomic<bool> waited{false};

	BOOST_REQUIRE(gate.TryBegin());
	std::thread waiter(
		[&]
		{
			gate.WaitIdle();
			waited = true;
		});
	std::this_thread::sleep_for(std::chrono::milliseconds(50));
	BOOST_CHECK(!waited);

	BOOST_CHECK(!gate.End());
	waiter.join();
	BOOST_CHECK(waited);
}

BOOST_AUTO_TEST_SUITE_END()
