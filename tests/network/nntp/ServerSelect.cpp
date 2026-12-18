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

#include <boost/test/unit_test.hpp>

#include <vector>

#include "ServerGate.h"
#include "ServerSelect.h"

BOOST_AUTO_TEST_SUITE(ServerSelectSuite)

using namespace network::nntp;

namespace
{

constexpr int64_t NOW = 1000;

ServerView Server(int id, int level, int freeConnections, int freeConnected = 0, bool optional = false, int group = 0)
{
	ServerView server;
	server.id = id;
	server.level = level;
	server.active = true;
	server.optional = optional;
	server.group = group;
	server.freeConnections = freeConnections;
	server.freeConnected = freeConnected;
	return server;
}

std::vector<int> Ids(const std::vector<ServerView>& servers, const std::vector<size_t>& indices)
{
	std::vector<int> ids;
	for (size_t index : indices)
	{
		ids.push_back(servers[index].id);
	}
	return ids;
}

} // namespace

BOOST_AUTO_TEST_CASE(ServerSelect_UsesLowestLevelWithCandidate)
{
	ServerGate gate(60);
	std::vector<ServerView> servers{Server(1, 0, 1), Server(2, 1, 1)};

	BOOST_CHECK(Ids(servers, SelectCandidates(servers, gate, NOW, 0, std::nullopt, {})) == std::vector<int>{1});
}

BOOST_AUTO_TEST_CASE(ServerSelect_EscalatesPastBlockedOptionalServer)
{
	ServerGate gate(60);
	gate.DialFailed(1, NOW);
	std::vector<ServerView> servers{Server(1, 0, 1, 0, true), Server(2, 1, 1)};

	BOOST_CHECK(Ids(servers, SelectCandidates(servers, gate, NOW, 0, std::nullopt, {})) == std::vector<int>{2});
}

BOOST_AUTO_TEST_CASE(ServerSelect_DoesNotEscalatePastBlockedRequiredServer)
{
	ServerGate gate(60);
	gate.DialFailed(1, NOW);
	std::vector<ServerView> servers{Server(1, 0, 1), Server(2, 1, 1)};

	BOOST_CHECK(SelectCandidates(servers, gate, NOW, 0, std::nullopt, {}).empty());
}

BOOST_AUTO_TEST_CASE(ServerSelect_BlockedServerWithLiveSessionIsStillUsable)
{
	ServerGate gate(60);
	gate.DialFailed(1, NOW);
	std::vector<ServerView> servers{Server(1, 0, 1, 1)};

	BOOST_CHECK(Ids(servers, SelectCandidates(servers, gate, NOW, 0, std::nullopt, {})) == std::vector<int>{1});
}

// Choosing a server that has an idle session dials nothing, so it must not lift the pacing for the dials that
// follow it. Only a session that was actually opened does that (ServerGate::DialSucceeded).
BOOST_AUTO_TEST_CASE(ServerSelect_ChoosingServerWithIdleSessionDoesNotLiftPacing)
{
	ServerGate gate(60);
	gate.DialFailed(1, NOW);
	std::vector<ServerView> servers{Server(1, 0, 1, 1)};

	BOOST_CHECK(!SelectCandidates(servers, gate, NOW, 0, std::nullopt, {}).empty());
	servers[0].freeConnected = 0;
	BOOST_CHECK(SelectCandidates(servers, gate, NOW, 0, std::nullopt, {}).empty());
}

BOOST_AUTO_TEST_CASE(ServerSelect_WantedServerRestrictsToItsGroup)
{
	ServerGate gate(60);
	std::vector<ServerView> servers{Server(1, 0, 1), Server(2, 0, 1, 0, false, 5), Server(3, 0, 1, 0, false, 5)};

	const std::vector<int> expected{2, 3};
	BOOST_CHECK(Ids(servers, SelectCandidates(servers, gate, NOW, 0, 2, {})) == expected);
}

BOOST_AUTO_TEST_CASE(ServerSelect_IgnoredServerAndItsGroupAreSkipped)
{
	ServerGate gate(60);
	std::vector<ServerView> servers{Server(1, 0, 1, 0, false, 5), Server(2, 0, 1, 0, false, 5), Server(3, 0, 1)};
	const std::vector<int> ignored{1};

	BOOST_CHECK(Ids(servers, SelectCandidates(servers, gate, NOW, 0, std::nullopt, ignored)) == std::vector<int>{3});
}

BOOST_AUTO_TEST_CASE(ServerSelect_IgnoredListDoesNotApplyWhenWantingServer)
{
	ServerGate gate(60);
	std::vector<ServerView> servers{Server(1, 0, 1)};
	const std::vector<int> ignored{1};

	BOOST_CHECK(Ids(servers, SelectCandidates(servers, gate, NOW, 0, 1, ignored)) == std::vector<int>{1});
}

BOOST_AUTO_TEST_CASE(ServerSelect_InactiveAndEmptyServersAreSkipped)
{
	ServerGate gate(60);
	ServerView inactive = Server(1, 0, 1);
	inactive.active = false;
	std::vector<ServerView> servers{inactive, Server(2, 0, 0)};

	BOOST_CHECK(SelectCandidates(servers, gate, NOW, 0, std::nullopt, {}).empty());
}

BOOST_AUTO_TEST_CASE(ServerSelect_QuotaBlockedLevelFallsThroughToNextLevel)
{
	ServerGate gate(60);
	ServerView blocked = Server(1, 0, 0);
	blocked.active = false;
	blocked.quotaBlocked = true;
	std::vector<ServerView> servers{blocked, Server(2, 1, 1)};

	BOOST_CHECK(Ids(servers, SelectCandidates(servers, gate, NOW, 0, std::nullopt, {})) == std::vector<int>{2});
}

BOOST_AUTO_TEST_CASE(ServerSelect_InactiveLevelStopsWalkWithoutQuota)
{
	ServerGate gate(60);
	ServerView inactive = Server(1, 0, 0);
	inactive.active = false;
	std::vector<ServerView> servers{inactive, Server(2, 1, 1)};

	BOOST_CHECK(SelectCandidates(servers, gate, NOW, 0, std::nullopt, {}).empty());
}

BOOST_AUTO_TEST_CASE(ServerSelect_BusyLevelStopsWalk)
{
	ServerGate gate(60);
	std::vector<ServerView> servers{Server(1, 0, 0), Server(2, 1, 1)};

	BOOST_CHECK(SelectCandidates(servers, gate, NOW, 0, std::nullopt, {}).empty());
}

BOOST_AUTO_TEST_CASE(ServerSelect_WantedQuotaBlockedServerReturnsNothing)
{
	ServerGate gate(60);
	ServerView blocked = Server(1, 0, 0);
	blocked.active = false;
	blocked.quotaBlocked = true;
	std::vector<ServerView> servers{blocked, Server(2, 1, 1)};

	BOOST_CHECK(SelectCandidates(servers, gate, NOW, 0, 1, {}).empty());
}

BOOST_AUTO_TEST_CASE(ServerSelect_WantedServerDoesNotEscalateToOtherLevelInGroup)
{
	ServerGate gate(60);
	ServerView blocked = Server(1, 0, 0, 0, false, 5);
	blocked.active = false;
	blocked.quotaBlocked = true;
	std::vector<ServerView> servers{blocked, Server(2, 1, 1, 0, false, 5)};

	BOOST_CHECK(SelectCandidates(servers, gate, NOW, 0, 1, {}).empty());
}

// A busy active sibling holds the level: a quota-blocked server beside it does not let the walk climb.
BOOST_AUTO_TEST_CASE(ServerSelect_BusySiblingKeepsLevelWhenAnotherIsQuotaBlocked)
{
	ServerGate gate(60);
	ServerView blocked = Server(1, 0, 0);
	blocked.active = false;
	blocked.quotaBlocked = true;
	std::vector<ServerView> servers{blocked, Server(2, 0, 0), Server(3, 1, 1)};

	BOOST_CHECK(SelectCandidates(servers, gate, NOW, 0, std::nullopt, {}).empty());
}

BOOST_AUTO_TEST_SUITE_END()
