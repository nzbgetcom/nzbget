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

#ifndef NETWORK_NNTP_SERVER_TABLE_H
#define NETWORK_NNTP_SERVER_TABLE_H

#include <map>
#include <optional>
#include <set>
#include <vector>

#include "NntpDispatcher.h"
#include "PipelineWindow.h"
#include "RefusalPolicy.h"
#include "SessionOpener.h"

namespace network::nntp
{

/// One configured server. view.id, level, group, optional, quotaBlocked and retention come from the config;
/// the component sets view.active (maxConnections > 0 and not quota-blocked) and the free connection counts from
/// maxConnections.
struct ServerConfig
{
	ServerView view;
	ServerCheck connect;
	int maxConnections{0};
	PipelineMode pipelining{PipelineMode::Auto};
};

/// What is known about each configured server: its settings and what it was seen to refuse. Guarded by the owner's
/// mutex.
class ServerTable
{
public:
	using Configs = std::map<int, ServerConfig>;

	/// Servers whose idle sessions must go under the new settings; quotaBlocked gets the newly blocked ones.
	std::vector<int> ChangedBy(const Configs& after, std::vector<int>& quotaBlocked) const;
	/// Takes the new settings and forgets every refusal.
	void Replace(Configs configs);
	/// Null for a server that is not configured.
	const ServerConfig* Find(int serverId) const;

	/// The server takes one request at a time: it is set to Sequential, or its pipelining is pinned.
	bool OneRequestAtATime(int serverId) const;
	/// A Pipelined server with its pipelining pinned is not used until the pin ends or the settings are replaced.
	bool Blocked(int serverId) const;
	/// The pipeline limits of a new connection.
	PipelineLimits Limits(int serverId) const;
	/// Counts a fetch refused for pipelining. Returns the server's mode when this refusal pins it.
	std::optional<PipelineMode> RefusePipelining(int serverId);
	void AcceptPipelining(int serverId) { m_pipelining.Accept(serverId); }
	/// The servers whose pipelining pin ended since the last call.
	std::vector<int> TakeLapsedPipelining() { return m_pipelining.TakeLapsed(RefusalPolicy::Clock::now()); }
	/// When the next pipelining pin ends, if one is active.
	std::optional<RefusalPolicy::Clock::time_point> NextPipeliningExpiry() const { return m_pipelining.NextExpiry(); }

	/// BODY requests of the server are answered with ARTICLE while its BODY pin is active.
	bool BodyUnsupported(int serverId) const { return m_body.Pinned(serverId, RefusalPolicy::Clock::now()); }
	/// Counts a lone 500 on BODY. True when this one pins the server to ARTICLE.
	bool RejectBody(int serverId) { return m_body.Refuse(serverId, RefusalPolicy::Clock::now(), true); }

private:
	PipelineMode ModeOf(int serverId) const;

	Configs m_configs;
	RefusalPolicy m_pipelining;
	RefusalPolicy m_body;
};

} // namespace network::nntp

#endif // NETWORK_NNTP_SERVER_TABLE_H
