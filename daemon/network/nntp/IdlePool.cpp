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

#include "IdlePool.h"

namespace network::nntp
{

void IdlePool::Park(int serverId, NntpSlot slot, std::chrono::steady_clock::time_point now)
{
	slot.idleSince = now;
	m_idle[serverId].push_back(std::move(slot));
}

std::optional<NntpSlot> IdlePool::TakeNewest(int serverId)
{
	const auto found = m_idle.find(serverId);
	if (found == m_idle.end() || found->second.empty())
	{
		return std::nullopt;
	}
	NntpSlot slot = std::move(found->second.back());
	found->second.pop_back();
	return slot;
}

size_t IdlePool::Count(int serverId) const
{
	const auto found = m_idle.find(serverId);
	return found == m_idle.end() ? 0 : found->second.size();
}

size_t IdlePool::Total() const
{
	size_t total = 0;
	for (const auto& [serverId, idle] : m_idle)
	{
		total += idle.size();
	}
	return total;
}

std::vector<IdlePool::Expired> IdlePool::ExtractExpired(std::chrono::steady_clock::time_point now,
														std::chrono::milliseconds hold,
														std::optional<std::chrono::steady_clock::time_point>& nextDue)
{
	// Reserved up front: a slot is moved out of the pool before it is pushed, so a throwing push would drop it.
	std::vector<Expired> expired;
	expired.reserve(Total());
	for (auto& [serverId, idle] : m_idle)
	{
		for (auto it = idle.begin(); it != idle.end();)
		{
			const auto due = it->idleSince + hold;
			if (due <= now)
			{
				expired.push_back(Expired{serverId, std::move(*it)});
				it = idle.erase(it);
			}
			else
			{
				if (!nextDue || due < *nextDue)
				{
					nextDue = due;
				}
				++it;
			}
		}
	}
	return expired;
}

std::vector<IdlePool::Expired> IdlePool::TrimOldest(const std::function<size_t(int)>& keepOf)
{
	std::vector<Expired> trimmed;
	trimmed.reserve(Total());
	for (auto& [serverId, idle] : m_idle)
	{
		const size_t keep = keepOf(serverId);
		while (idle.size() > keep)
		{
			trimmed.push_back(Expired{serverId, std::move(idle.front())});
			idle.erase(idle.begin());
		}
	}
	return trimmed;
}

std::vector<NntpSlot> IdlePool::DrainAll()
{
	std::vector<NntpSlot> all;
	all.reserve(Total());
	for (auto& [serverId, idle] : m_idle)
	{
		for (NntpSlot& slot : idle)
		{
			all.push_back(std::move(slot));
		}
	}
	m_idle.clear();
	return all;
}

} // namespace network::nntp
