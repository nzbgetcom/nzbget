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
#include <limits>
#include <vector>

namespace network::nntp
{

namespace
{

enum class Disposition
{
	Usable,
	Hold,
	TransientSkip,
	PermanentSkip,
	Barrier,
	Neutral,
};

} // namespace

void NormalizeLevels(std::span<ServerView> servers)
{
	std::vector<int> rawLevels;
	rawLevels.reserve(servers.size());
	for (const ServerView& server : servers)
	{
		if (server.level >= 0)
		{
			rawLevels.push_back(server.level);
		}
	}
	if (rawLevels.empty())
	{
		for (ServerView& server : servers)
		{
			server.level = -1;
		}
		return;
	}

	std::ranges::sort(rawLevels);
	const auto duplicates = std::ranges::unique(rawLevels);
	rawLevels.erase(duplicates.begin(), duplicates.end());

	const int minLevel = rawLevels.front();
	std::vector<int> normalized(servers.size(), -1);
	int nextLevel = 0;
	for (const int raw : rawLevels)
	{
		const bool lowest = raw == minLevel;
		if (!lowest)
		{
			const bool hasActive = std::ranges::any_of(servers,
				[raw](const ServerView& server) { return server.level == raw && server.active; });
			if (!hasActive)
			{
				continue;
			}
			++nextLevel;
		}
		for (size_t index = 0; index < servers.size(); ++index)
		{
			if (servers[index].level != raw)
			{
				continue;
			}
			const bool routed = lowest || servers[index].active;
			normalized[index] = routed ? nextLevel : -1;
		}
	}
	for (size_t index = 0; index < servers.size(); ++index)
	{
		servers[index].level = normalized[index];
	}
}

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

RouteDecision DecideRoute(std::span<const ServerView> servers, const ServerGate& gate, const RouteQuery& query,
						  std::vector<size_t>* candidates, const std::function<bool(int)>& mayOpen)
{
	if (candidates)
	{
		candidates->clear();
	}

	const ServerView* want =
		query.wantServerId ? FindServer(servers, *query.wantServerId) : nullptr;
	if (query.wantServerId && (!want || want->level < 0))
	{
		return {};
	}

	const auto permanentSkip = [&](const ServerView& server)
	{
		return RetentionExceeded(server, query.fileTime, query.now) ||
			(!want && IsIgnored(server, servers, query.failedServerIds));
	};
	const auto classify = [&](const ServerView& server, bool levelHasPermanent) -> Disposition
	{
		if (permanentSkip(server))
		{
			return Disposition::PermanentSkip;
		}
		if (!server.active)
		{
			if (server.quotaBlocked)
			{
				return Disposition::TransientSkip;
			}
			return levelHasPermanent ? Disposition::Neutral : Disposition::Barrier;
		}
		// An idle connection with a live session can serve without dialing, even while the server is paced.
		if (server.freeConnections > 0 && server.freeConnected > 0)
		{
			return Disposition::Usable;
		}
		const bool mayDial = gate.MayDial(server.id, query.now);
		if (server.optional && !mayDial)
		{
			return Disposition::TransientSkip;
		}
		if (server.freeConnections == 0)
		{
			return Disposition::Hold;
		}
		if (!mayDial || (mayOpen && !mayOpen(server.id)))
		{
			return Disposition::Hold;
		}
		return Disposition::Usable;
	};

	// Joining rides an existing lease: the target needs no slot and no dial permission, but must still be the first
	// eligible route level.
	if (query.joinServerId != 0)
	{
		const ServerView* target = FindServer(servers, query.joinServerId);
		if (!target || target->level < 0 || !target->active || permanentSkip(*target))
		{
			return {};
		}
		if (want)
		{
			if (target->level != want->level || !MatchesWant(*want, *target))
			{
				return {};
			}
			return {RouteOutcome::Found, target->level};
		}
		for (int level = 0; level < target->level; ++level)
		{
			bool hasPermanent = false;
			for (const ServerView& server : servers)
			{
				if (server.level == level && permanentSkip(server))
				{
					hasPermanent = true;
					break;
				}
			}
			bool usable = false;
			bool stops = false;
			for (const ServerView& server : servers)
			{
				if (server.level != level)
				{
					continue;
				}
				const Disposition disposition = classify(server, hasPermanent);
				if (disposition == Disposition::Usable)
				{
					usable = true;
				}
				else if (disposition == Disposition::Hold || disposition == Disposition::Barrier)
				{
					stops = true;
				}
			}
			if (usable || stops)
			{
				return {};
			}
		}
		return {RouteOutcome::Found, target->level};
	}

	int maxLevel = -1;
	for (const ServerView& server : servers)
	{
		maxLevel = std::max(maxLevel, server.level);
	}
	if (maxLevel < 0)
	{
		return {};
	}
	const int startLevel = want ? want->level : 0;
	const int endLevel = want ? want->level : maxLevel;
	bool sawTransient = false;
	bool sawPermanent = false;
	for (int level = startLevel; level <= endLevel; ++level)
	{
		bool hasPermanent = false;
		for (const ServerView& server : servers)
		{
			if (server.level == level && (!want || MatchesWant(*want, server)) && permanentSkip(server))
			{
				hasPermanent = true;
				break;
			}
		}
		bool hasUsable = false;
		bool hasHold = false;
		bool hasBarrier = false;
		bool hasTransient = false;
		for (size_t index = 0; index < servers.size(); ++index)
		{
			const ServerView& server = servers[index];
			if (server.level != level || (want && !MatchesWant(*want, server)))
			{
				continue;
			}
			const Disposition disposition = classify(server, hasPermanent);
			if (disposition == Disposition::Usable)
			{
				hasUsable = true;
				if (candidates)
				{
					candidates->push_back(index);
				}
			}
			else if (disposition == Disposition::Hold)
			{
				hasHold = true;
			}
			else if (disposition == Disposition::Barrier)
			{
				hasBarrier = true;
			}
			else if (disposition == Disposition::TransientSkip)
			{
				hasTransient = true;
			}
		}
		if (hasUsable)
		{
			return {RouteOutcome::Found, level};
		}
		if (hasHold || hasBarrier)
		{
			return {};
		}
		if (want)
		{
			if (hasTransient)
			{
				return {};
			}
			return hasPermanent ? RouteDecision{RouteOutcome::Exhausted, -1} : RouteDecision{};
		}
		sawTransient = sawTransient || hasTransient;
		sawPermanent = sawPermanent || hasPermanent;
	}
	if (sawTransient)
	{
		return {};
	}
	return sawPermanent ? RouteDecision{RouteOutcome::Exhausted, -1} : RouteDecision{};
}

} // namespace network::nntp
