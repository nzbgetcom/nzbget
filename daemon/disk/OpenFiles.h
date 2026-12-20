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

#ifndef OPENFILES_H
#define OPENFILES_H

#include <algorithm>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

#include "PositionalFile.h"

namespace disk
{

// Keeps the output files of partly downloaded NZB files open between articles, so an article does not
// reopen its file. Least recently used files are dropped beyond the limit; a holder keeps its handle usable.
class OpenFiles
{
public:
	// Default number of output files kept open at once; bounds descriptor/memory usage versus reopen cost.
	static constexpr size_t DEFAULT_MAX_OPEN_FILES = 64;
	// A limit of zero would make Acquire evict from an empty list, so it is raised to one.
	explicit OpenFiles(size_t maxOpen = DEFAULT_MAX_OPEN_FILES) : m_maxOpen(std::max<size_t>(1, maxOpen)) {}

	// Returns the open handle for fileId, opening path for writing when it is not open. Null with errmsg on failure.
	std::shared_ptr<PositionalFile> Acquire(int64_t fileId, const char* path, std::string& errmsg);
	// Forgets fileId's handle and returns it, still open, to the caller; null when it was not open.
	std::shared_ptr<PositionalFile> Release(int64_t fileId);
	// Forgets fileId's handle. Holders of the handle keep the file open until they drop it.
	void Close(int64_t fileId);

private:
	struct Entry
	{
		int64_t fileId;
		std::shared_ptr<PositionalFile> file;
	};

	std::mutex m_mutex;
	std::list<Entry> m_lru; // most recently used first
	std::unordered_map<int64_t, std::list<Entry>::iterator> m_index;
	size_t m_maxOpen;
};

} // namespace disk

#endif
