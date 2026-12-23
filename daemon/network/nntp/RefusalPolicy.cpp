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
#include "RefusalPolicy.h"

#include <algorithm>

namespace network::nntp
{

void RefusalPolicy::Reset(std::span<const int> serverIds)
{
	// Built before the member changes, so a bad_alloc leaves the policy as it was.
	std::map<int, Server> servers;
	for (const int serverId : serverIds)
	{
		servers.try_emplace(serverId);
	}
	m_servers = std::move(servers);
}

bool RefusalPolicy::Pinned(int serverId, Clock::time_point now) const
{
	const auto server = m_servers.find(serverId);
	return server != m_servers.end() && server->second.pinnedUntil && now < *server->second.pinnedUntil;
}

bool RefusalPolicy::Refuse(int serverId, Clock::time_point now, bool timed)
{
	const auto server = m_servers.find(serverId);
	if (server == m_servers.end() || Pinned(serverId, now))
	{
		return false;
	}
	Server& state = server->second;
	if (state.refusals > 0 && now - state.lastRefusal > PIN_TIME)
	{
		state.refusals = 0;
	}
	state.lastRefusal = now;
	if (++state.refusals < 2)
	{
		return false;
	}
	state.refusals = 0;
	state.pinnedUntil = timed ? now + PIN_TIME : Clock::time_point::max();
	return true;
}

void RefusalPolicy::Accept(int serverId)
{
	const auto server = m_servers.find(serverId);
	if (server != m_servers.end())
	{
		server->second.refusals = 0;
	}
}

std::vector<int> RefusalPolicy::TakeLapsed(Clock::time_point now)
{
	// The ids are collected before any pin is cleared, so a bad_alloc leaves every pin for the next call.
	std::vector<int> lapsed;
	for (const auto& [serverId, state] : m_servers)
	{
		if (state.pinnedUntil && *state.pinnedUntil <= now)
		{
			lapsed.push_back(serverId);
		}
	}
	for (const int serverId : lapsed)
	{
		m_servers[serverId].pinnedUntil.reset();
	}
	return lapsed;
}

std::optional<RefusalPolicy::Clock::time_point> RefusalPolicy::NextExpiry() const
{
	std::optional<Clock::time_point> next;
	for (const auto& [serverId, state] : m_servers)
	{
		if (state.pinnedUntil && *state.pinnedUntil != Clock::time_point::max() && (!next || *state.pinnedUntil < *next))
		{
			next = state.pinnedUntil;
		}
	}
	return next;
}

} // namespace network::nntp
