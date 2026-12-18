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

#include "ServerSelect.h"

#include <algorithm>

namespace network::nntp
{

namespace
{

// Idle connections on a level, counting active servers only.
int FreeOnLevel(std::span<const ServerView> servers, int level)
{
	int free = 0;
	for (const ServerView& server : servers)
	{
		if (server.active && server.level == level)
		{
			free += server.freeConnections;
		}
	}
	return free;
}

bool QuotaBlockedOnLevel(std::span<const ServerView> servers, int level)
{
	return std::any_of(servers.begin(), servers.end(),
		[level](const ServerView& server) { return server.quotaBlocked && server.level == level; });
}

} // namespace

bool IsIgnored(const ServerView& candidate, std::span<const ServerView> servers, std::span<const int> ignoredIds)
{
	for (int ignoredId : ignoredIds)
	{
		const ServerView* ignored = FindServer(servers, ignoredId);
		if (ignored && (ignored->id == candidate.id ||
						(ignored->group > 0 && ignored->group == candidate.group && ignored->level == candidate.level)))
		{
			return true;
		}
	}
	return false;
}

std::vector<size_t> SelectCandidates(std::span<const ServerView> servers, const ServerGate& gate, int64_t now,
									 int startLevel, std::optional<int> wantServerId,
									 std::span<const int> ignoredServerIds, const std::function<bool(int)>& mayOpen)
{
	const ServerView* want = wantServerId ? FindServer(servers, *wantServerId) : nullptr;
	if (wantServerId && !want)
	{
		return {};
	}

	// The walk ends at the first level without idle connections; a level held back
	// only by quota is passed over (see LevelUnavailable).
	for (int level = std::max(startLevel, 0); FreeOnLevel(servers, level) > 0 || QuotaBlockedOnLevel(servers, level);
		 level++)
	{
		std::vector<size_t> candidates;
		for (size_t index = 0; index < servers.size(); index++)
		{
			const ServerView& server = servers[index];
			if (!server.active || server.level != level || server.freeConnections == 0)
			{
				continue;
			}
			if (want && !MatchesWant(*want, server))
			{
				continue;
			}
			// An idle connection with a live session is usable even while its server is paced: reusing it dials
			// nothing. Choosing the server does not lift the pacing; only a session that was actually opened does.
			const bool openingBlocked = mayOpen && !mayOpen(server.id);
			if (server.freeConnected == 0 && (openingBlocked || !gate.MayDial(server.id, now)))
			{
				continue;
			}

			if (!want && IsIgnored(server, servers, ignoredServerIds))
			{
				continue;
			}
			candidates.push_back(index);
		}

		if (!candidates.empty())
		{
			return candidates;
		}

		// A wanted server is never replaced by one from another level.
		if (want)
		{
			return {};
		}

		// Stop unless every active server on this level is optional and blocked; then the next level may be used.
		for (const ServerView& server : servers)
		{
			if (server.level == level && !LevelUnavailable(server, gate, now))
			{
				return {};
			}
		}
	}

	return {};
}

} // namespace network::nntp
