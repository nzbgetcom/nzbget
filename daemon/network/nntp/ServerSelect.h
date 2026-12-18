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

#ifndef NETWORK_NNTP_SERVER_SELECT_H
#define NETWORK_NNTP_SERVER_SELECT_H

#include <algorithm>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <vector>

#include "ServerGate.h"

namespace network::nntp
{

/// Snapshot of one server as seen by the dispatcher (guarded by the component's mutex).
struct ServerView
{
	int id{0};
	int level{-1};		// normalized level; -1 = disabled
	int group{0};		// 0 = no group
	bool active{false}; // enabled and maxConnections > 0
	bool optional{false};
	bool quotaBlocked{false}; // quota reached: the server is inactive but its level stays on the walk
	int retention{0};		// days; 0 = unlimited
	int connections{0};		// configured maximum; busy = connections - freeConnections
	int freeConnections{0}; // idle connections of this server
	int freeConnected{0};	// idle connections that still hold a live session
};

/// The server with the id, or null.
template <typename Server>
Server* FindServer(std::span<Server> servers, int id)
{
	const auto it = std::find_if(servers.begin(), servers.end(), [id](const ServerView& s) { return s.id == id; });
	return it == servers.end() ? nullptr : &*it;
}

/// An article older than the server's retention cannot be taken from it.
inline bool RetentionExceeded(const ServerView& server, int64_t fileTime, int64_t now)
{
	return server.retention > 0 && (now - fileTime) / 86400 > server.retention;
}

/// The wanted server itself, or a server of its group: the only servers a desired article may use.
inline bool MatchesWant(const ServerView& want, const ServerView& server)
{
	return server.id == want.id || (want.group > 0 && want.group == server.group);
}

/// A server that cannot take articles now. An optional server blocked by pacing does not hold back the next level.
inline bool LevelUnavailable(const ServerView& server, const ServerGate& gate, int64_t now)
{
	return !server.active || (server.optional && !gate.MayDial(server.id, now));
}

/// True when the candidate is one of the ignored servers or in the same group on the same level as one of them.
bool IsIgnored(const ServerView& candidate, std::span<const ServerView> servers, std::span<const int> ignoredIds);

/// Indices of servers that can serve the next article, from the lowest level that has one.
/// An empty result means wait. The caller picks one of the candidates (randomly, to spread load
/// across servers).
std::vector<size_t> SelectCandidates(std::span<const ServerView> servers, const ServerGate& gate, int64_t now,
									 int startLevel, std::optional<int> wantServerId,
									 std::span<const int> ignoredServerIds,
									 const std::function<bool(int)>& mayOpen = {});

} // namespace network::nntp

#endif
