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

#include <algorithm>
#include <cstdint>
#include <limits>
#include <random>
#include <utility>
#include <vector>

#include "WrittenRanges.h"

using network::nntp::WrittenRanges;

namespace
{

struct Range
{
	int64_t offset;
	int64_t size;
};

// The loop MatchesExpectation used before WrittenRanges: the reference for every answer.
bool LinearOverlaps(const std::vector<Range>& ranges, int64_t offset, int64_t size, int64_t bound)
{
	if (bound <= 0)
	{
		return false;
	}
	const int64_t end = offset + size;
	for (const Range& range : ranges)
	{
		if (range.offset < 0 || range.size <= 0 || range.offset >= bound)
		{
			continue;
		}
		const int64_t rangeEnd = range.size > bound - range.offset ? bound : range.offset + range.size;
		if (offset < rangeEnd && range.offset < end)
		{
			return true;
		}
	}
	return false;
}

// MatchesExpectation rejects an article that does not fit the file before it asks about overlaps, and it admits an
// article only when it starts inside the file. Both answers are compared under that precondition.
bool Admits(const WrittenRanges& written, int64_t offset, int64_t size, int64_t bound)
{
	return bound > 0 && offset < bound && offset + size <= bound && written.Overlaps(offset, offset + size);
}

} // namespace

BOOST_AUTO_TEST_SUITE(NetworkTest)

BOOST_AUTO_TEST_CASE(WrittenRanges_EmptyOverlapsNothing)
{
	WrittenRanges written;
	BOOST_CHECK(!written.Overlaps(0, 100));
	BOOST_CHECK(!written.Overlaps(0, 0));
}

BOOST_AUTO_TEST_CASE(WrittenRanges_TouchingRangeDoesNotOverlap)
{
	WrittenRanges written;
	written.Add(0, 100);
	BOOST_CHECK(!written.Overlaps(100, 150));
	BOOST_CHECK(written.Overlaps(99, 150));
	// An empty article on the shared boundary is not inside either range.
	BOOST_CHECK(!written.Overlaps(100, 100));
}

BOOST_AUTO_TEST_CASE(WrittenRanges_EmptyArticleInsideRangeOverlaps)
{
	WrittenRanges written;
	written.Add(0, 100);
	BOOST_CHECK(written.Overlaps(50, 50));
	BOOST_CHECK(!written.Overlaps(0, 0));
}

BOOST_AUTO_TEST_CASE(WrittenRanges_InvalidRangesAreIgnored)
{
	WrittenRanges written;
	written.Add(-1, 100);
	written.Add(10, 0);
	written.Add(10, -5);
	BOOST_CHECK(!written.Overlaps(0, 100));
}

BOOST_AUTO_TEST_CASE(WrittenRanges_OverlappingRangesMerge)
{
	WrittenRanges written;
	written.Add(0, 100);
	written.Add(50, 100);
	written.Add(200, 10);
	BOOST_CHECK(written.Overlaps(120, 130));
	BOOST_CHECK(!written.Overlaps(150, 160));
	BOOST_CHECK(written.Overlaps(205, 206));
}

BOOST_AUTO_TEST_CASE(WrittenRanges_RangeAddedBetweenOthersKeepsGaps)
{
	WrittenRanges written;
	written.Add(0, 10);
	written.Add(20, 10);
	written.Add(10, 10);
	BOOST_CHECK(!written.Overlaps(30, 40));
	BOOST_CHECK(written.Overlaps(29, 30));
}

// A range that starts left of an overlapped one takes its key: the merge must keep the earlier start.
BOOST_AUTO_TEST_CASE(WrittenRanges_MergeKeepsEarliestStart)
{
	WrittenRanges written;
	written.Add(10, 10);
	written.Add(5, 10);
	BOOST_CHECK(written.Overlaps(5, 6));
	BOOST_CHECK(written.Overlaps(14, 15));
	BOOST_CHECK(written.Overlaps(15, 16));
	BOOST_CHECK(!written.Overlaps(20, 21));
	BOOST_CHECK(!written.Overlaps(0, 5));
}

BOOST_AUTO_TEST_CASE(WrittenRanges_EndSaturatesAtMaximum)
{
	const int64_t max = std::numeric_limits<int64_t>::max();
	WrittenRanges written;
	written.Add(max - 5, 100);
	BOOST_CHECK(written.Overlaps(max - 3, max - 2));
	BOOST_CHECK(!written.Overlaps(0, max - 6));
}

// Random ranges, including invalid ones, against the reference loop. Covers overlaps, duplicates and every bound.
BOOST_AUTO_TEST_CASE(WrittenRanges_AgreesWithLinearReference)
{
	std::mt19937 rng(42);
	std::uniform_int_distribution<int64_t> offsetDist(-3, 2000);
	std::uniform_int_distribution<int64_t> sizeDist(-2, 300);
	std::uniform_int_distribution<int64_t> queryDist(0, 2100);
	const int64_t bounds[] = {0, 1, 1000, 2000, 5000};

	for (int round = 0; round < 100; ++round)
	{
		std::vector<Range> ranges;
		WrittenRanges written;
		const int count = static_cast<int>(rng() % 25);
		for (int i = 0; i < count; ++i)
		{
			const Range range{offsetDist(rng), sizeDist(rng)};
			ranges.push_back(range);
			written.Add(range.offset, range.size);
		}
		for (int query = 0; query < 40; ++query)
		{
			const int64_t offset = queryDist(rng);
			const int64_t size = std::max<int64_t>(0, sizeDist(rng));
			for (const int64_t bound : bounds)
			{
				const bool expected = bound > 0 && offset < bound && offset + size <= bound &&
									  LinearOverlaps(ranges, offset, size, bound);
				BOOST_REQUIRE_EQUAL(Admits(written, offset, size, bound), expected);
			}
		}
	}
}

BOOST_AUTO_TEST_SUITE_END()
