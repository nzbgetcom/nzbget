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
#include <set>
#include <thread>
#include "DownloadInfo.h"

BOOST_AUTO_TEST_SUITE(QueueTest)

// Downloads come from several threads, e.g. from the nzb-directory and from the API. Everything finds them by their id.
BOOST_AUTO_TEST_CASE(IdsAreUniqueAcrossThreads)
{
	constexpr int THREADS = 4;
	constexpr int DOWNLOADS = 5000;
	std::vector<std::vector<int>> ids(THREADS);
	std::vector<std::thread> threads;

	for (std::vector<int>& own : ids)
	{
		threads.emplace_back([&own]
		{
			for (int i = 0; i < DOWNLOADS; i++)
			{
				own.push_back(NzbInfo().GetId());
			}
		});
	}
	for (std::thread& thread : threads)
	{
		thread.join();
	}

	std::set<int> unique;
	for (const std::vector<int>& own : ids)
	{
		unique.insert(own.begin(), own.end());
	}
	BOOST_CHECK_EQUAL(unique.size(), THREADS * DOWNLOADS);
}

BOOST_AUTO_TEST_SUITE_END()
