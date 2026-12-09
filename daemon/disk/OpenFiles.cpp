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

#include "OpenFiles.h"

namespace disk
{

std::shared_ptr<PositionalFile> OpenFiles::Acquire(int64_t fileId, const char* path, std::string& errmsg)
{
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		const auto found = m_index.find(fileId);
		if (found != m_index.end())
		{
			m_lru.splice(m_lru.begin(), m_lru, found->second);
			return found->second->file;
		}
	}

	// Opened outside the lock: a slow filesystem must not stall Acquire on the other lanes.
	auto file = std::make_shared<PositionalFile>();
	if (!file->Open(path, errmsg))
	{
		return nullptr;
	}

	// Declared before the lock, so a file dropped here is closed after the lock is released.
	std::shared_ptr<PositionalFile> dropped;
	std::lock_guard<std::mutex> lock(m_mutex);
	const auto found = m_index.find(fileId);
	if (found != m_index.end())
	{
		// Another Acquire opened the same file meanwhile; keep its handle, ours closes with this scope.
		m_lru.splice(m_lru.begin(), m_lru, found->second);
		return found->second->file;
	}

	if (m_lru.size() >= m_maxOpen)
	{
		dropped = std::move(m_lru.back().file);
		m_index.erase(m_lru.back().fileId);
		m_lru.pop_back();
	}
	m_lru.push_front(Entry{fileId, file});
	m_index[fileId] = m_lru.begin();
	return file;
}

std::shared_ptr<PositionalFile> OpenFiles::Release(int64_t fileId)
{
	// Moved out and destroyed by the caller after the lock is released, like the evicted handle in Acquire.
	std::shared_ptr<PositionalFile> released;
	std::lock_guard<std::mutex> lock(m_mutex);

	const auto found = m_index.find(fileId);
	if (found != m_index.end())
	{
		released = std::move(found->second->file);
		m_lru.erase(found->second);
		m_index.erase(found);
	}
	return released;
}

void OpenFiles::Close(int64_t fileId) { Release(fileId); }

void OpenFiles::CloseAll()
{
	// Declared before the lock, so the files are closed after the lock is released.
	std::list<Entry> dropped;
	std::lock_guard<std::mutex> lock(m_mutex);
	m_index.clear();
	dropped.swap(m_lru);
}

} // namespace disk
