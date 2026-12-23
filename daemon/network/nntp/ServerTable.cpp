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
#include <utility>

#include "ServerTable.h"

namespace network::nntp
{

// Changed are the servers removed, resized, switched to another pipelining mode or newly blocked by quota; the last are
// also reported in quotaBlocked, because their running leases are cancelled.
std::vector<int> ServerTable::ChangedBy(const Configs& after, std::vector<int>& quotaBlocked) const
{
	std::vector<int> changed;
	for (const auto& [serverId, old] : m_configs)
	{
		const auto found = after.find(serverId);
		const bool newlyBlocked = found != after.end() && found->second.view.quotaBlocked && !old.view.quotaBlocked;
		if (newlyBlocked)
		{
			quotaBlocked.push_back(serverId);
		}
		if (newlyBlocked || found == after.end() || old.pipelining != found->second.pipelining ||
			old.maxConnections != found->second.maxConnections)
		{
			changed.push_back(serverId);
		}
	}
	return changed;
}

void ServerTable::Replace(Configs configs)
{
	std::vector<int> serverIds;
	serverIds.reserve(configs.size());
	std::ranges::for_each(configs, [&serverIds](const auto& entry) { serverIds.push_back(entry.first); });
	// Refusals restart with the settings: a reload does not carry a server's refusal over.
	m_pipelining.Reset(serverIds);
	m_body.Reset(serverIds);
	m_configs = std::move(configs);
}

const ServerConfig* ServerTable::Find(int serverId) const
{
	const auto config = m_configs.find(serverId);
	return config == m_configs.end() ? nullptr : &config->second;
}

PipelineMode ServerTable::ModeOf(int serverId) const
{
	const ServerConfig* config = Find(serverId);
	return config ? config->pipelining : PipelineMode::Auto;
}

bool ServerTable::OneRequestAtATime(int serverId) const
{
	return ModeOf(serverId) == PipelineMode::Sequential || m_pipelining.Pinned(serverId, RefusalPolicy::Clock::now());
}

bool ServerTable::Blocked(int serverId) const
{
	return ModeOf(serverId) == PipelineMode::Pipelined && m_pipelining.Pinned(serverId, RefusalPolicy::Clock::now());
}

PipelineLimits ServerTable::Limits(int serverId) const
{
	const ServerConfig* config = Find(serverId);
	return config ? LimitsFor(config->pipelining, static_cast<size_t>(std::max(1, config->maxConnections)))
				  : LimitsFor(PipelineMode::Auto);
}

// One refused fetch can be a transient 500; only a second one within PIN_TIME, with no accepted fetch in
// between, pins the server.
std::optional<PipelineMode> ServerTable::RefusePipelining(int serverId)
{
	if (!m_pipelining.Refuse(serverId, RefusalPolicy::Clock::now(), ModeOf(serverId) == PipelineMode::Pipelined))
	{
		return std::nullopt;
	}
	return ModeOf(serverId);
}

} // namespace network::nntp
