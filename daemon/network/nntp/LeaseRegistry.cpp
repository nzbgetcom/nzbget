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

namespace
{

void PostCancel(const std::shared_ptr<asio::cancellation_signal>& signal, const async::Executor& executor) noexcept
{
	try
	{
		asio::post(executor,
				   [signal]
				   {
					   try
					   {
						   signal->emit(asio::cancellation_type::all);
					   }
					   catch (...)
					   {
					   }
				   });
	}
	catch (...)
	{
		// The post cannot be queued: the lease finishes on its own.
	}
}

} // namespace

std::vector<LeaseRegistry::CancelTarget> LeaseRegistry::TargetsForFiles(std::span<const int64_t> fileIds) const
{
	std::vector<CancelTarget> targets;
	for (const auto& [key, task] : m_running)
	{
		const bool matches = std::ranges::any_of(task.fileIds,
												 [&](int64_t active)
												 { return std::ranges::binary_search(fileIds, active); });
		if (matches)
		{
			targets.push_back(CancelTarget{task.signal, task.executor, task.serverId});
		}
	}
	return targets;
}

std::vector<LeaseRegistry::CancelTarget> LeaseRegistry::TargetsForServers(std::span<const int> serverIds) const
{
	std::vector<CancelTarget> targets;
	for (const auto& [key, task] : m_running)
	{
		if (std::ranges::find(serverIds, task.serverId) != serverIds.end())
		{
			targets.push_back(CancelTarget{task.signal, task.executor, task.serverId});
		}
	}
	return targets;
}

void LeaseRegistry::Deliver(std::span<const CancelTarget> targets) noexcept
{
	for (const CancelTarget& target : targets)
	{
		PostCancel(target.signal, target.executor);
	}
}

void LeaseRegistry::CancelAll() noexcept
{
	for (const auto& [key, task] : m_running)
	{
		PostCancel(task.signal, task.executor);
	}
}

void LeaseRegistry::WaitEmpty(std::unique_lock<std::mutex>& lock)
{
	m_done.wait(lock, [this] { return m_running.empty(); });
}

void LeaseRegistry::NotifyDone() noexcept { m_done.notify_all(); }

} // namespace network::nntp
