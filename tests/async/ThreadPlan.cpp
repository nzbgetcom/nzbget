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

#include <algorithm>
#include <ranges>

#include <boost/test/unit_test.hpp>

#include "Async.h"

BOOST_AUTO_TEST_SUITE(ThreadPlanSuite)

// The network pool keeps two threads even with one connection: HTTP requests share it with the connections.
BOOST_AUTO_TEST_CASE(ThreadPlan_AutomaticSizesFollowConnectionsAboveTwoNetworkThreads)
{
	struct Row
	{
		size_t cores;
		size_t connections;
		size_t disk;
		size_t network;
	};
	const Row rows[] = {
		{0, 0, 1, 2},		{1, 0, 1, 2},		{1, 4, 1, 2},		{4, 0, 1, 2},		{4, 1, 1, 2},
		{4, 4, 2, 2},		{4, 16, 2, 2},		{4, 50, 2, 2},		{8, 16, 2, 6},		{16, 0, 1, 2},
		{16, 1, 1, 2},		{16, 4, 4, 4},		{16, 16, 4, 12},	{16, 50, 4, 12},	{256, 0, 1, 2},
		{256, 1, 1, 2},		{256, 4, 4, 4},		{256, 16, 16, 16},	{256, 50, 50, 50},	{256, 1000, 64, 99},
	};
	std::ranges::for_each(rows,
						  [](const Row& row)
						  {
							  const async::ThreadPlan plan = async::MakeThreadPlan(row.cores, row.connections, 0, 0);
							  BOOST_TEST_CONTEXT("cores=" << row.cores << " connections=" << row.connections)
							  {
								  BOOST_CHECK_EQUAL(plan.disk, row.disk);
								  BOOST_CHECK_EQUAL(plan.network, row.network);
							  }
						  });
}

BOOST_AUTO_TEST_CASE(ThreadPlan_AutomaticNetworkNeverBelowTwoAndDiskNeverBelowOne)
{
	for (size_t cores : std::views::iota(size_t{0}, size_t{257}))
	{
		for (size_t connections : {size_t{0}, size_t{1}, size_t{4}, size_t{16}, size_t{50}})
		{
			const async::ThreadPlan plan = async::MakeThreadPlan(cores, connections, 0, 0);
			BOOST_TEST_CONTEXT("cores=" << cores << " connections=" << connections)
			{
				BOOST_CHECK_GE(plan.disk, 1U);
				BOOST_CHECK_GE(plan.network, 2U);
				if (cores >= 4 && connections >= 2)
				{
					BOOST_CHECK_GE(plan.disk, 2U);
				}
			}
		}
	}
}

BOOST_AUTO_TEST_CASE(ThreadPlan_AutomaticSizesNeverExceedConnectionsOrPoolLimit)
{
	for (size_t cores : std::views::iota(size_t{0}, size_t{513}))
	{
		const async::ThreadPlan plan = async::MakeThreadPlan(cores, 1000, 0, 0);
		const size_t connections = 3;
		const async::ThreadPlan bounded = async::MakeThreadPlan(cores, connections, 0, 0);
		BOOST_TEST_CONTEXT("cores=" << cores)
		{
			BOOST_CHECK_LE(plan.disk, async::MAX_POOL_THREADS);
			BOOST_CHECK_LE(plan.network, async::MAX_POOL_THREADS);
			BOOST_CHECK_LE(bounded.disk, connections);
			BOOST_CHECK_LE(bounded.network, std::max(connections, size_t{2}));
		}
	}
}

// Up to MAX_POOL_THREADS cores, the network share (three quarters) is not cut by the pool limit. Three cores is the
// smallest machine where the two-thread network minimum and the one disk thread fit without oversubscription.
BOOST_AUTO_TEST_CASE(ThreadPlan_AutomaticSizesUseEveryCoreWhenConnectionsCoverThem)
{
	for (size_t cores : std::views::iota(size_t{3}, async::MAX_POOL_THREADS + 1))
	{
		const async::ThreadPlan plan = async::MakeThreadPlan(cores, cores, 0, 0);
		BOOST_TEST_CONTEXT("cores=" << cores)
		{
			BOOST_CHECK_EQUAL(plan.network + plan.disk, cores);
		}
	}
}

// On one or two cores the plan is three threads: two network (the minimum) and one disk.
BOOST_AUTO_TEST_CASE(ThreadPlan_AutomaticSizesNeverOversubscribeCores)
{
	for (size_t cores : std::views::iota(size_t{1}, size_t{257}))
	{
		const async::ThreadPlan plan = async::MakeThreadPlan(cores, 1000, 0, 0);
		BOOST_TEST_CONTEXT("cores=" << cores)
		{
			BOOST_CHECK_LE(plan.network + plan.disk, std::max(cores, size_t{3}));
		}
	}
}

BOOST_AUTO_TEST_CASE(ThreadPlan_ConfiguredCountsAreUsedVerbatim)
{
	for (size_t value : {size_t{1}, size_t{7}, size_t{99}})
	{
		const async::ThreadPlan plan = async::MakeThreadPlan(1, 2, value, value);
		BOOST_TEST_CONTEXT("value=" << value)
		{
			BOOST_CHECK_EQUAL(plan.network, value);
			BOOST_CHECK_EQUAL(plan.disk, value);
		}
	}
	const async::ThreadPlan plan = async::MakeThreadPlan(16, 1, 14, 0);
	BOOST_CHECK_EQUAL(plan.network, 14U);
	BOOST_CHECK_EQUAL(plan.disk, 1U);
}

BOOST_AUTO_TEST_CASE(ThreadPlan_ConfiguredNetworkLeavesRemainingCoresToDisk)
{
	struct Row
	{
		size_t networkOverride;
		size_t disk;
	};
	const Row rows[] = {{14, 2}, {2, 4}, {16, 1}};
	std::ranges::for_each(rows,
						  [](const Row& row)
						  {
							  const async::ThreadPlan plan = async::MakeThreadPlan(16, 50, row.networkOverride, 0);
							  BOOST_TEST_CONTEXT("network=" << row.networkOverride)
							  {
								  BOOST_CHECK_EQUAL(plan.disk, row.disk);
								  BOOST_CHECK_EQUAL(plan.network, row.networkOverride);
							  }
						  });
}

BOOST_AUTO_TEST_CASE(ThreadPlan_ConfiguredDiskLeavesRemainingCoresToNetwork)
{
	const async::ThreadPlan plan = async::MakeThreadPlan(8, 50, 0, 3);
	BOOST_CHECK_EQUAL(plan.network, 5U);
	BOOST_CHECK_EQUAL(plan.disk, 3U);

	const async::ThreadPlan saturated = async::MakeThreadPlan(8, 50, 0, 10);
	BOOST_CHECK_EQUAL(saturated.network, 2U);
	BOOST_CHECK_EQUAL(saturated.disk, 10U);
}

BOOST_AUTO_TEST_CASE(ThreadPlan_ConfiguredCountReplacesAutomaticSize)
{
	const async::ThreadPlan plan = async::MakeThreadPlan(8, 7, 3, 1);
	BOOST_CHECK_EQUAL(plan.network, 3U);
	BOOST_CHECK_EQUAL(plan.disk, 1U);
}

BOOST_AUTO_TEST_SUITE_END()
