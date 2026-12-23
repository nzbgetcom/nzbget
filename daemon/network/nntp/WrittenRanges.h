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

#ifndef NETWORK_NNTP_WRITTEN_RANGES_H
#define NETWORK_NNTP_WRITTEN_RANGES_H

#include <cstdint>
#include <map>
#include <mutex>

namespace network::nntp
{

/// Byte ranges already written for one file, kept as disjoint intervals. The owner adds ranges, while fetch executors
/// ask whether an article would overwrite one. The mutex is the only synchronization.
class WrittenRanges final
{
public:
	/// Records [offset, offset + size). Negative offsets and empty ranges are ignored; the end saturates.
	void Add(int64_t offset, int64_t size);

	/// True when [offset, end) shares a byte with a written range. An empty [offset, offset) counts only when it lies
	/// strictly inside a range, so an article starting at the end of a range does not overlap it.
	bool Overlaps(int64_t offset, int64_t end) const;

private:
	mutable std::mutex m_mutex;
	std::map<int64_t, int64_t> m_ranges; // start -> end; ranges never overlap, touching ones stay apart
};

} // namespace network::nntp

#endif // NETWORK_NNTP_WRITTEN_RANGES_H
