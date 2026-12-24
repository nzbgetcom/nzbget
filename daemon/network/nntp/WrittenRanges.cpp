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

#include "WrittenRanges.h"

#include <algorithm>
#include <iterator>
#include <limits>

namespace network::nntp
{

void WrittenRanges::Add(int64_t offset, int64_t size)
{
	if (offset < 0 || size <= 0)
	{
		return;
	}
	const int64_t end = size > std::numeric_limits<int64_t>::max() - offset ? std::numeric_limits<int64_t>::max()
																			 : offset + size;

	std::lock_guard<std::mutex> lock(m_mutex);
	// The first range that may overlap: one that starts at or before offset and reaches past it, or the first one
	// that starts after it. Ranges that only touch are not merged, so an empty article on their boundary stays free.
	auto first = m_ranges.upper_bound(offset);
	if (first != m_ranges.begin() && std::prev(first)->second > offset)
	{
		--first;
	}
	int64_t mergedStart = offset;
	int64_t mergedEnd = end;
	auto last = first;
	for (; last != m_ranges.end() && last->first < mergedEnd; ++last)
	{
		mergedStart = std::min(mergedStart, last->first);
		mergedEnd = std::max(mergedEnd, last->second);
	}
	if (first == last)
	{
		m_ranges.emplace(mergedStart, mergedEnd);
		return;
	}
	// The node of the first overlapping range is reused with its new key: inserting a node allocates nothing, so a
	// failed allocation cannot drop coverage that was already recorded.
	const auto following = std::next(first);
	auto node = m_ranges.extract(first);
	m_ranges.erase(following, last);
	node.key() = mergedStart;
	node.mapped() = mergedEnd;
	m_ranges.insert(std::move(node));
}

bool WrittenRanges::Overlaps(int64_t offset, int64_t end) const
{
	std::lock_guard<std::mutex> lock(m_mutex);
	// Disjoint ranges sorted by start are also sorted by end, so only the last range that starts before end can reach
	// past offset.
	const auto after = m_ranges.lower_bound(end);
	return after != m_ranges.begin() && std::prev(after)->second > offset;
}

} // namespace network::nntp
