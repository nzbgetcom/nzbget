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

BOOST_AUTO_TEST_SUITE(QueueTest)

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
	BOOST_CHECK(gate.End() == ProgressCommitGate::EndAction::SaveProgress);

	BOOST_CHECK(gate.TryBegin());
	BOOST_CHECK(gate.End() == ProgressCommitGate::EndAction::None);
}

BOOST_AUTO_TEST_CASE(FinishedCommitDoesNotBlockTheNextOne)
{
	ProgressCommitGate gate;

	BOOST_CHECK(gate.TryBegin());
	BOOST_CHECK(gate.End() == ProgressCommitGate::EndAction::None);
	BOOST_CHECK(gate.TryBegin());
	BOOST_CHECK(gate.End() == ProgressCommitGate::EndAction::None);
}

BOOST_AUTO_TEST_CASE(FullSaveDuringCommitIsDeferredUntilEndAndSupersedesDirty)
{
	ProgressCommitGate gate;

	BOOST_REQUIRE(gate.TryBegin());
	BOOST_CHECK(!gate.TryBegin()); // dirty
	BOOST_CHECK(!gate.BeginSave()); // pending full save supersedes the dirty progress save
	BOOST_CHECK(gate.End() == ProgressCommitGate::EndAction::SaveFull);
	// A pending full save suppresses progress commits until the deferred save claims it.
	BOOST_CHECK(!gate.TryBegin());
	BOOST_CHECK(gate.TakePendingFullSave());
	BOOST_CHECK(!gate.TakePendingFullSave());
	BOOST_CHECK(gate.TryBegin());
	BOOST_CHECK(gate.End() == ProgressCommitGate::EndAction::None);
}

BOOST_AUTO_TEST_CASE(SynchronousFullSaveSupersedesPendingSave)
{
	ProgressCommitGate gate;

	BOOST_REQUIRE(gate.TryBegin());
	BOOST_CHECK(!gate.BeginSave());
	BOOST_CHECK(gate.End() == ProgressCommitGate::EndAction::SaveFull);
	// Another full save under the queue guard runs now and satisfies the pending one.
	BOOST_CHECK(gate.BeginSave());
	BOOST_CHECK(!gate.TakePendingFullSave());
	BOOST_CHECK(gate.TryBegin());
	BOOST_CHECK(gate.End() == ProgressCommitGate::EndAction::None);
}

BOOST_AUTO_TEST_CASE(BeginSaveClearsDirtyWhenIdle)
{
	ProgressCommitGate gate;

	BOOST_CHECK(gate.BeginSave());
	BOOST_CHECK(gate.TryBegin());
	BOOST_CHECK(!gate.BeginSave());
	BOOST_CHECK(gate.End() == ProgressCommitGate::EndAction::SaveFull);
	BOOST_CHECK(gate.TakePendingFullSave());
	BOOST_CHECK(gate.BeginSave());
	BOOST_CHECK(gate.TryBegin());
	BOOST_CHECK(gate.End() == ProgressCommitGate::EndAction::None);
}

BOOST_AUTO_TEST_SUITE_END()
