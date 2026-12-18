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

#include "LeaseRegistry.h"

namespace network::nntp
{

void LeaseRegistry::Add(Key key, Running running) { m_running.emplace(key, std::move(running)); }

Running* LeaseRegistry::Find(Key key)
{
	const auto found = m_running.find(key);
	return found == m_running.end() ? nullptr : &found->second;
}

void LeaseRegistry::Erase(Key key) { m_running.erase(key); }

size_t LeaseRegistry::CancelFiles(std::span<const int64_t> fileIds)
{
	size_t signalled = 0;
	for (const auto& [key, task] : m_running)
	{
		const bool matches = std::ranges::any_of(task.fileIds,
												 [&](int64_t active)
												 { return std::ranges::binary_search(fileIds, active); });
		if (matches)
		{
			asio::post(task.executor, [signal = task.signal] { signal->emit(asio::cancellation_type::all); });
			++signalled;
		}
	}
	return signalled;
}

void LeaseRegistry::CancelAll()
{
	for (const auto& [key, task] : m_running)
	{
		asio::post(task.executor, [signal = task.signal] { signal->emit(asio::cancellation_type::all); });
	}
}

void LeaseRegistry::WaitEmpty(std::unique_lock<std::mutex>& lock)
{
	m_done.wait(lock, [this] { return m_running.empty(); });
}

void LeaseRegistry::NotifyDone() noexcept { m_done.notify_all(); }

} // namespace network::nntp
