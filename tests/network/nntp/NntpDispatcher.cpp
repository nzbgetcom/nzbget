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

#include "NntpDispatcher.h"

BOOST_AUTO_TEST_SUITE(NetworkTest)

using namespace network::nntp;

namespace
{

constexpr int64_t NOW = 1000;
constexpr int64_t RETRY_INTERVAL = 60;

ServerView Server(int id, int level, int freeConnections, bool optional = false, int retention = 0)
{
	ServerView server;
	server.id = id;
	server.level = level;
	server.active = true;
	server.optional = optional;
	server.retention = retention;
	server.freeConnections = freeConnections;
	server.connections = freeConnections;
	return server;
}

std::vector<ServerView> WithServerSwitchedOff(std::vector<ServerView> servers, int id)
{
	for (ServerView& server : servers)
	{
		if (server.id == id)
		{
			server.active = false;
			server.level = -1;
		}
	}
	return servers;
}

// The article's attempt ends and its connection goes back, as the component does it.
Step ReleaseTask(NntpDispatcher& dispatcher, ArticleTask& task, const Acquired& lease, Outcome outcome, int64_t now)
{
	const Step step = dispatcher.Settle(task, lease.serverId, outcome, now);
	dispatcher.ReleaseConnection(lease.reservation, lease.serverId, outcome != Outcome::Disconnected);
	return step;
}

} // namespace

BOOST_AUTO_TEST_CASE(NntpDispatcher_LeasesLowestLevelAndWaitsWhenBusy)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	dispatcher.SetServers({Server(1, 0, 1), Server(2, 1, 1)});
	ArticleTask task = dispatcher.Begin(NOW, 0, false, false);

	Acquired first = dispatcher.Acquire(task, NOW);
	BOOST_CHECK(first.step == Step::Leased);
	BOOST_CHECK(first.serverId == 1);
	BOOST_CHECK(dispatcher.Acquire(task, NOW).step == Step::Wait);
}

BOOST_AUTO_TEST_CASE(NntpDispatcher_InUseCountsLeasedConnections)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	dispatcher.SetServers({Server(1, 0, 2)});
	ArticleTask task = dispatcher.Begin(NOW, 0, false, false);
	BOOST_REQUIRE_EQUAL(dispatcher.InUse(1), 0);

	Acquired lease = dispatcher.Acquire(task, NOW);
	BOOST_REQUIRE(lease.step == Step::Leased);
	BOOST_CHECK_EQUAL(dispatcher.InUse(1), 1);
	dispatcher.ReleaseConnection(lease.reservation, 1, true);
	BOOST_CHECK_EQUAL(dispatcher.InUse(1), 0);
	BOOST_CHECK_EQUAL(dispatcher.InUse(9), 0);
}

BOOST_AUTO_TEST_CASE(NntpDispatcher_HasFreeConnectionTracksLeasesAndActiveServers)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	dispatcher.SetServers({Server(1, 0, 1)});
	BOOST_CHECK(dispatcher.HasFreeConnection());
	ArticleTask task = dispatcher.Begin(NOW, 0, false, false);
	Acquired lease = dispatcher.Acquire(task, NOW);
	BOOST_REQUIRE(lease.step == Step::Leased);
	BOOST_CHECK(!dispatcher.HasFreeConnection());
	dispatcher.ReleaseConnection(lease.reservation, 1, true);
	BOOST_CHECK(dispatcher.HasFreeConnection());
	dispatcher.Deactivate(1);
	BOOST_CHECK(!dispatcher.HasFreeConnection());
}

BOOST_AUTO_TEST_CASE(NntpDispatcher_FinishedReturnsConnection)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	dispatcher.SetServers({Server(1, 0, 1)});
	ArticleTask task = dispatcher.Begin(NOW, 0, false, false);

	Acquired lease = dispatcher.Acquire(task, NOW);
	BOOST_CHECK(ReleaseTask(dispatcher, task, lease, Outcome::Finished, NOW) == Step::Finished);
	BOOST_CHECK(dispatcher.Acquire(task, NOW).step == Step::Leased);
}

// A paced server without a free connection is not waited for: its dial is not what the pump is waiting on.
BOOST_AUTO_TEST_CASE(NntpDispatcher_NextDialAtSkipsServersWithoutFreeConnection)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	dispatcher.SetServers({Server(1, 0, 1), Server(2, 0, 0)});
	BOOST_CHECK(!dispatcher.NextDialAt(NOW).has_value());

	dispatcher.DialFailed(1, NOW);
	dispatcher.DialFailed(2, NOW - 30);
	BOOST_CHECK_EQUAL(dispatcher.NextDialAt(NOW).value_or(-1), NOW + RETRY_INTERVAL);
}

BOOST_AUTO_TEST_CASE(NntpDispatcher_NextDialAtIsEarliestPacedServer)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	dispatcher.SetServers({Server(1, 0, 1), Server(2, 0, 1)});

	dispatcher.DialFailed(1, NOW);
	dispatcher.DialFailed(2, NOW - 30);
	BOOST_CHECK_EQUAL(dispatcher.NextDialAt(NOW).value_or(-1), NOW + 30);
}

// A closed idle session must stop counting as live, or a blocked server keeps being picked.
// Taking a connection that already holds a live session dials nothing, so it is not the server's probe.
BOOST_AUTO_TEST_CASE(NntpDispatcher_LeaseOnLiveIdleSessionIsNotAProbe)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	dispatcher.SetServers({Server(1, 0, 1)});
	ArticleTask opener = dispatcher.Begin(NOW, 0, false, false);
	const Acquired opened = dispatcher.Acquire(opener, NOW);
	BOOST_REQUIRE(opened.reservation.probing);
	ReleaseTask(dispatcher, opener, opened, Outcome::Finished, NOW);

	ArticleTask reuser = dispatcher.Begin(NOW, 0, false, false);
	const Acquired reused = dispatcher.Acquire(reuser, NOW);
	BOOST_REQUIRE(reused.step == Step::Leased);
	BOOST_CHECK(!reused.reservation.probing);
}

BOOST_AUTO_TEST_CASE(NntpDispatcher_ReleaseIdleSessionStopsBlockedServerCountingAsLive)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	dispatcher.SetServers({Server(1, 0, 2)});
	ArticleTask first = dispatcher.Begin(NOW, 0, false, false);
	ArticleTask second = dispatcher.Begin(NOW, 0, false, false);
	Acquired firstLease = dispatcher.Acquire(first, NOW);
	Acquired secondLease = dispatcher.Acquire(second, NOW);
	BOOST_REQUIRE(firstLease.step == Step::Leased);
	BOOST_REQUIRE(secondLease.step == Step::Leased);
	ReleaseTask(dispatcher, second, secondLease, Outcome::Finished, NOW);
	dispatcher.DialFailed(firstLease.serverId, NOW);
	dispatcher.ReleaseConnection(firstLease.reservation, firstLease.serverId, false);

	dispatcher.ReleaseIdleSession(1);

	ArticleTask third = dispatcher.Begin(NOW, 0, false, false);
	BOOST_CHECK(dispatcher.Acquire(third, NOW).step == Step::Wait);
}

BOOST_AUTO_TEST_CASE(NntpDispatcher_NotFoundTriesOtherServersThenEscalates)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	dispatcher.SetServers({Server(1, 0, 1), Server(2, 0, 1), Server(3, 1, 1)});
	ArticleTask task = dispatcher.Begin(NOW, 0, false, false);

	const Acquired firstLease = dispatcher.Acquire(task, NOW);
	BOOST_CHECK(ReleaseTask(dispatcher, task, firstLease, Outcome::NotFound, NOW) == Step::Continue);
	const Acquired secondLease = dispatcher.Acquire(task, NOW);
	BOOST_CHECK(secondLease.serverId != firstLease.serverId && (secondLease.serverId == 1 || secondLease.serverId == 2));
	BOOST_CHECK(ReleaseTask(dispatcher, task, secondLease, Outcome::Rejected, NOW) == Step::Continue);

	Acquired escalated = dispatcher.Acquire(task, NOW);
	BOOST_CHECK(escalated.step == Step::Leased);
	BOOST_CHECK(escalated.serverId == 3);
}

BOOST_AUTO_TEST_CASE(NntpDispatcher_NotFoundOnLastLevelFailsArticle)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	dispatcher.SetServers({Server(1, 0, 1)});
	ArticleTask task = dispatcher.Begin(NOW, 0, false, false);

	const Acquired lease = dispatcher.Acquire(task, NOW);
	BOOST_CHECK(ReleaseTask(dispatcher, task, lease, Outcome::NotFound, NOW) == Step::Failed);
}

BOOST_AUTO_TEST_CASE(NntpDispatcher_FailedRetriesSameServerThenFails)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 2);
	dispatcher.SetServers({Server(1, 0, 1)});
	ArticleTask task = dispatcher.Begin(NOW, 0, false, false);

	const Acquired lease = dispatcher.Acquire(task, NOW);
	BOOST_CHECK(ReleaseTask(dispatcher, task, lease, Outcome::Failed, NOW) == Step::Continue);
	Acquired retry = dispatcher.Acquire(task, NOW);
	BOOST_CHECK(retry.step == Step::Leased && retry.serverId == 1);
	BOOST_CHECK(ReleaseTask(dispatcher, task, retry, Outcome::Failed, NOW) == Step::Failed);
}

BOOST_AUTO_TEST_CASE(NntpDispatcher_CrcErrorFailsOverWithoutSameServerRetry)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 3);
	dispatcher.SetServers({Server(1, 0, 1), Server(2, 0, 1)});
	ArticleTask task = dispatcher.Begin(NOW, 0, false, false);

	const Acquired first = dispatcher.Acquire(task, NOW);
	BOOST_CHECK(ReleaseTask(dispatcher, task, first, Outcome::Rejected, NOW) == Step::Continue);
	Acquired second = dispatcher.Acquire(task, NOW);
	BOOST_CHECK(second.step == Step::Leased);
	BOOST_CHECK(second.serverId != first.serverId);
}

BOOST_AUTO_TEST_CASE(NntpDispatcher_ArticleRetriesAtLeastOne)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 0);
	dispatcher.SetServers({Server(1, 0, 1)});
	ArticleTask task = dispatcher.Begin(NOW, 0, false, false);

	const Acquired lease = dispatcher.Acquire(task, NOW);
	BOOST_CHECK(ReleaseTask(dispatcher, task, lease, Outcome::Failed, NOW) == Step::Failed);
}

BOOST_AUTO_TEST_CASE(NntpDispatcher_DialFailureBlocksServerWithoutFailingArticle)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	dispatcher.SetServers({Server(1, 0, 1), Server(2, 0, 1)});
	ArticleTask task = dispatcher.Begin(NOW, 0, false, false);

	const Acquired firstLease = dispatcher.Acquire(task, NOW);
	const int first = firstLease.serverId;
	dispatcher.DialFailed(first, NOW);
	dispatcher.ReleaseConnection(firstLease.reservation, first, false);
	const Acquired secondLease = dispatcher.Acquire(task, NOW);
	const int second = secondLease.serverId;
	BOOST_CHECK(second != first);
	dispatcher.DialFailed(second, NOW);
	dispatcher.ReleaseConnection(secondLease.reservation, second, false);

	BOOST_CHECK(dispatcher.Acquire(task, NOW).step == Step::Wait);
	BOOST_CHECK(dispatcher.Acquire(task, NOW + RETRY_INTERVAL).step == Step::Leased);
}

BOOST_AUTO_TEST_CASE(NntpDispatcher_BlockedOptionalServerEscalates)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	dispatcher.SetServers({Server(1, 0, 1, true), Server(2, 1, 1)});
	ArticleTask task = dispatcher.Begin(NOW, 0, false, false);

	const Acquired firstLease = dispatcher.Acquire(task, NOW);
	const int first = firstLease.serverId;
	BOOST_CHECK(first == 1);
	dispatcher.DialFailed(first, NOW);
	dispatcher.ReleaseConnection(firstLease.reservation, first, false);
	Acquired next = dispatcher.Acquire(task, NOW);
	BOOST_CHECK(next.step == Step::Leased && next.serverId == 2);
}

BOOST_AUTO_TEST_CASE(NntpDispatcher_DesiredServerFailsWithoutEscalation)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	dispatcher.SetServers({Server(1, 0, 1), Server(2, 1, 1)});
	ArticleTask task = dispatcher.Begin(NOW, 1, false, false);

	Acquired lease = dispatcher.Acquire(task, NOW);
	BOOST_CHECK(lease.step == Step::Leased && lease.serverId == 1);
	BOOST_CHECK(ReleaseTask(dispatcher, task, lease, Outcome::NotFound, NOW) == Step::Failed);
}

BOOST_AUTO_TEST_CASE(NntpDispatcher_RetentionSkipsOutdatedServer)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	dispatcher.SetServers({Server(1, 0, 1, false, 100), Server(2, 1, 1)});
	ArticleTask task = dispatcher.Begin(0, 0, false, false);

	Acquired lease = dispatcher.Acquire(task, 200 * 86400);
	BOOST_CHECK(lease.step == Step::Leased && lease.serverId == 2);
	BOOST_CHECK(task.failedServers.empty());
}

// Raw levels are canonicalized once before routing: the same servers at shifted raw levels are the same routing.
BOOST_AUTO_TEST_CASE(NntpDispatcher_NormalizesLevelsAcrossSnapshots)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	dispatcher.SetServers({Server(1, 1, 1), Server(2, 2, 1)});
	ArticleTask task = dispatcher.Begin(NOW, 0, false, false);
	const Acquired lease = dispatcher.Acquire(task, NOW);
	BOOST_REQUIRE(lease.step == Step::Leased && lease.serverId == 1);

	dispatcher.SetServers({Server(1, 5, 1), Server(2, 9, 1)});
	BOOST_CHECK(ReleaseTask(dispatcher, task, lease, Outcome::Failed, NOW) != Step::Retry);
}

// An inactive non-quota server at the lowest configured level holds the route: a higher level does not take over.
BOOST_AUTO_TEST_CASE(NntpDispatcher_LowestInactiveLevelWaitsWithoutEscalating)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	ServerView inactive = Server(1, 0, 1);
	inactive.active = false;
	dispatcher.SetServers({inactive, Server(2, 1, 1)});
	ArticleTask task = dispatcher.Begin(NOW, 0, false, false);

	BOOST_CHECK(dispatcher.Acquire(task, NOW).step == Step::Wait);
}

BOOST_AUTO_TEST_CASE(NntpDispatcher_LowestQuotaBlockedLevelClimbsToNextLevel)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	ServerView blocked = Server(1, 0, 0);
	blocked.active = false;
	blocked.quotaBlocked = true;
	dispatcher.SetServers({blocked, Server(2, 1, 1)});
	ArticleTask task = dispatcher.Begin(NOW, 0, false, false);

	BOOST_CHECK(dispatcher.Acquire(task, NOW).step == Step::Leased);
}

BOOST_AUTO_TEST_CASE(NntpDispatcher_DesiredServerOnHigherLevelStartsAtItsLevel)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	dispatcher.SetServers({Server(1, 0, 1), Server(2, 1, 1)});
	ArticleTask task = dispatcher.Begin(NOW, 2, false, false);

	const Acquired lease = dispatcher.Acquire(task, NOW);
	BOOST_CHECK(lease.step == Step::Leased && lease.serverId == 2);
}

BOOST_AUTO_TEST_CASE(NntpDispatcher_BusyDesiredServerWaitsWithoutEscalating)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	dispatcher.SetServers({Server(1, 0, 0), Server(2, 1, 1)});
	ArticleTask task = dispatcher.Begin(NOW, 1, false, false);

	BOOST_CHECK(dispatcher.Acquire(task, NOW).step == Step::Wait);
}

BOOST_AUTO_TEST_CASE(NntpDispatcher_OutdatedDesiredServerFails)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	dispatcher.SetServers({Server(1, 0, 1, false, 10), Server(2, 1, 1)});
	ArticleTask task = dispatcher.Begin(NOW, 1, false, false);

	BOOST_CHECK(dispatcher.Acquire(task, NOW + 11 * 86400).step == Step::Failed);
}

BOOST_AUTO_TEST_CASE(NntpDispatcher_PauseAndTempPauseHoldArticlesUnlessForced)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	dispatcher.SetServers({Server(1, 0, 4)});

	ArticleTask plain = dispatcher.Begin(NOW, 0, false, false);
	ArticleTask forced = dispatcher.Begin(NOW, 0, true, false);
	ArticleTask extra = dispatcher.Begin(NOW, 0, false, true);

	dispatcher.SetAdmission(Admission{true, false, {}});
	BOOST_CHECK(dispatcher.Acquire(plain, NOW).step == Step::Retry);
	BOOST_CHECK(dispatcher.Acquire(forced, NOW).step == Step::Leased);

	dispatcher.SetAdmission(Admission{false, true, {}});
	BOOST_CHECK(dispatcher.Acquire(plain, NOW).step == Step::Retry);
	BOOST_CHECK(dispatcher.Acquire(extra, NOW).step == Step::Leased);
}

BOOST_AUTO_TEST_CASE(NntpDispatcher_NewGenerationRestartsOldArticles)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	dispatcher.SetServers({Server(1, 0, 1)});
	ArticleTask oldTask = dispatcher.Begin(NOW, 0, false, false);
	const Acquired lease = dispatcher.Acquire(oldTask, NOW);

	// A changed retention is a changed routing: the old article starts over.
	dispatcher.SetServers({Server(1, 0, 1, false, 30)});
	BOOST_CHECK(ReleaseTask(dispatcher, oldTask, lease, Outcome::Finished, NOW) == Step::Retry);
	// The old task starts over on the new list and takes the connection its release returned.
	BOOST_CHECK(dispatcher.Acquire(oldTask, NOW).step == Step::Leased);
	// The single connection is now held by oldTask, so a new task waits for it.
	ArticleTask newTask = dispatcher.Begin(NOW, 0, false, false);
	BOOST_CHECK(dispatcher.Acquire(newTask, NOW).step == Step::Wait);
}

// Switching a server off changes neither the routing of the waiting articles nor their retry state, so the article
// that fails now keeps its place instead of starting over.
BOOST_AUTO_TEST_CASE(NntpDispatcher_SwitchingAServerOffKeepsWaitingArticles)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	dispatcher.SetServers({Server(1, 0, 1), Server(3, 0, 1), Server(2, 1, 1)});
	ArticleTask task = dispatcher.Begin(NOW, 1, false, false);
	const Acquired lease = dispatcher.Acquire(task, NOW);

	ServerView off = Server(1, -1, 1);
	off.active = false;
	dispatcher.SetServers({off, Server(3, 0, 1), Server(2, 1, 1)});
	BOOST_CHECK(ReleaseTask(dispatcher, task, lease, Outcome::Failed, NOW) != Step::Retry);
}

// Switching off the last active server of a level leaves an article waiting on that level unservable: it restarts.
BOOST_AUTO_TEST_CASE(NntpDispatcher_SwitchingOffTheLastServerOfALevelRestartsWaitingArticles)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	dispatcher.SetServers({Server(1, 0, 1), Server(2, 1, 1)});
	ArticleTask task = dispatcher.Begin(NOW, 2, false, false);
	const Acquired lease = dispatcher.Acquire(task, NOW);
	BOOST_REQUIRE(lease.step == Step::Leased);

	ServerView off = Server(2, -1, 1);
	off.active = false;
	dispatcher.SetServers({Server(1, 0, 1), off});
	BOOST_CHECK(ReleaseTask(dispatcher, task, lease, Outcome::Failed, NOW) == Step::Retry);
}

// Every server of the article's level has failed or is off: the article moves up a level, as when the last one fails.
// Until the switch the sibling has not failed the article, so the article waits on its level.
BOOST_AUTO_TEST_CASE(NntpDispatcher_SwitchedOffSiblingLetsFailedArticleClimb)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	const std::vector<ServerView> servers{Server(1, 0, 1), Server(2, 0, 1), Server(3, 1, 1)};
	dispatcher.SetServers(servers);
	ArticleTask task = dispatcher.Begin(NOW, 0, false, false);
	const Acquired failedLease = dispatcher.Acquire(task, NOW);
	ArticleTask other = dispatcher.Begin(NOW, 0, false, false);
	const Acquired busyLease = dispatcher.Acquire(other, NOW);
	BOOST_REQUIRE(failedLease.step == Step::Leased && busyLease.step == Step::Leased);
	BOOST_REQUIRE(ReleaseTask(dispatcher, task, failedLease, Outcome::Failed, NOW) == Step::Continue);
	BOOST_REQUIRE(dispatcher.Acquire(task, NOW).step == Step::Wait);

	dispatcher.SetServers(WithServerSwitchedOff(servers, busyLease.serverId));
	const Acquired next = dispatcher.Acquire(task, NOW);
	BOOST_CHECK(next.step == Step::Leased && next.serverId == 3);
}

// An optional sibling that is busy and has not failed keeps a failed article on its level. Once a connection failure
// blocks it, it no longer holds the article back: the optional flag lets the article go on to the next level.
BOOST_AUTO_TEST_CASE(NntpDispatcher_BlockedOptionalSiblingLetsFailedArticleClimb)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	ServerView optional = Server(2, 0, 0, true);
	optional.connections = 1;
	dispatcher.SetServers({Server(1, 0, 1), optional, Server(3, 1, 1)});
	ArticleTask task = dispatcher.Begin(NOW, 0, false, false);
	const Acquired failedLease = dispatcher.Acquire(task, NOW);
	BOOST_REQUIRE(failedLease.step == Step::Leased && failedLease.serverId == 1);
	BOOST_REQUIRE(ReleaseTask(dispatcher, task, failedLease, Outcome::Failed, NOW) == Step::Continue);
	BOOST_REQUIRE(dispatcher.Acquire(task, NOW).step == Step::Wait);

	dispatcher.DialFailed(2, NOW);
	const Acquired next = dispatcher.Acquire(task, NOW);
	BOOST_CHECK(next.step == Step::Leased && next.serverId == 3);
}

// On the last level there is no higher level to move to: once the failed server's sibling is off, the article fails.
BOOST_AUTO_TEST_CASE(NntpDispatcher_SwitchedOffSiblingFailsArticleOnLastLevel)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	const std::vector<ServerView> servers{Server(1, 0, 1), Server(2, 0, 1)};
	dispatcher.SetServers(servers);
	ArticleTask task = dispatcher.Begin(NOW, 0, false, false);
	const Acquired failedLease = dispatcher.Acquire(task, NOW);
	BOOST_REQUIRE(ReleaseTask(dispatcher, task, failedLease, Outcome::Failed, NOW) == Step::Continue);
	const Acquired sibling = dispatcher.Acquire(task, NOW);
	BOOST_REQUIRE(sibling.step == Step::Leased && sibling.serverId != failedLease.serverId);

	dispatcher.SetServers(WithServerSwitchedOff(servers, sibling.serverId));
	BOOST_CHECK(dispatcher.Acquire(task, NOW).step == Step::Failed);
}

// A server switched back on may be the level an article climbed past, so the waiting articles start over.
// Switching a server on restarts the article's retries, but it never goes back to a server it already failed on.
BOOST_AUTO_TEST_CASE(NntpDispatcher_SwitchedOnServerIsNotRetriedByAnArticleThatFailedOnIt)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	const std::vector<ServerView> servers{Server(1, 0, 1), Server(2, 0, 1), Server(3, 1, 1)};
	dispatcher.SetServers(servers);
	ArticleTask task = dispatcher.Begin(NOW, 0, false, false);
	const Acquired failedLease = dispatcher.Acquire(task, NOW);
	ArticleTask other = dispatcher.Begin(NOW, 0, false, false);
	const Acquired busyLease = dispatcher.Acquire(other, NOW);
	BOOST_REQUIRE(ReleaseTask(dispatcher, task, failedLease, Outcome::Failed, NOW) == Step::Continue);
	dispatcher.SetServers(WithServerSwitchedOff(servers, busyLease.serverId));
	BOOST_REQUIRE(dispatcher.Acquire(task, NOW).serverId == 3);

	dispatcher.SetServers(servers);
	const Acquired restarted = dispatcher.Acquire(task, NOW);
	BOOST_CHECK(!(restarted.step == Step::Leased && restarted.serverId == failedLease.serverId));
}

// A wanted server switched off is no longer wanted: the article goes to another server of its level instead of
// waiting for the one that is off.
BOOST_AUTO_TEST_CASE(NntpDispatcher_WantedServerSwitchedOffIsNoLongerWanted)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 3);
	dispatcher.SetServers({Server(1, 0, 1), Server(3, 0, 1)});
	ArticleTask task = dispatcher.Begin(NOW, 1, false, false);
	const Acquired lease = dispatcher.Acquire(task, NOW);
	BOOST_REQUIRE(lease.step == Step::Leased);
	// Failed once with retries left: the article stays wanted on server 1.
	BOOST_REQUIRE(ReleaseTask(dispatcher, task, lease, Outcome::Failed, NOW) != Step::Retry);

	ServerView off = Server(1, -1, 1);
	off.active = false;
	dispatcher.SetServers({off, Server(3, 0, 1)});
	BOOST_CHECK(dispatcher.Acquire(task, NOW).step == Step::Leased);
}

// The joined article rides the connection the head holds: Join takes no count and Settle returns none.
BOOST_AUTO_TEST_CASE(NntpDispatcher_JoinSharesHeadConnectionWithoutCountingIt)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	dispatcher.SetServers({Server(1, 0, 1)});
	ArticleTask head = dispatcher.Begin(NOW, 0, false, false);
	ArticleTask member = dispatcher.Begin(NOW, 0, false, false);
	const Acquired lease = dispatcher.Acquire(head, NOW);
	BOOST_REQUIRE(lease.step == Step::Leased);

	BOOST_CHECK(dispatcher.Join(member, lease.serverId, NOW));
	BOOST_CHECK(dispatcher.Settle(member, lease.serverId, Outcome::Finished, NOW) == Step::Finished);
	BOOST_CHECK(dispatcher.Settle(head, lease.serverId, Outcome::Finished, NOW) == Step::Finished);
	ArticleTask next = dispatcher.Begin(NOW, 0, false, false);
	BOOST_CHECK(dispatcher.Acquire(next, NOW).step == Step::Wait);

	dispatcher.ReleaseConnection(lease.reservation, lease.serverId, true);
	BOOST_CHECK(dispatcher.Acquire(next, NOW).step == Step::Leased);
}

BOOST_AUTO_TEST_CASE(NntpDispatcher_JoinRefusesOtherDesiredServer)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	dispatcher.SetServers({Server(1, 0, 1), Server(2, 0, 1)});
	ArticleTask head = dispatcher.Begin(NOW, 1, false, false);
	const Acquired lease = dispatcher.Acquire(head, NOW);
	BOOST_REQUIRE(lease.serverId == 1);

	ArticleTask member = dispatcher.Begin(NOW, 2, false, false);
	BOOST_CHECK(!dispatcher.Join(member, lease.serverId, NOW));
}

BOOST_AUTO_TEST_CASE(NntpDispatcher_JoinRefusesServerTheArticleFailed)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	dispatcher.SetServers({Server(1, 0, 2)});
	ArticleTask head = dispatcher.Begin(NOW, 0, false, false);
	const Acquired lease = dispatcher.Acquire(head, NOW);

	ArticleTask member = dispatcher.Begin(NOW, 0, false, false);
	member.failedServers.push_back(lease.serverId);
	BOOST_CHECK(!dispatcher.Join(member, lease.serverId, NOW));
}

BOOST_AUTO_TEST_CASE(NntpDispatcher_JoinRefusesOutdatedArticle)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	dispatcher.SetServers({Server(1, 0, 2, false, 100)});
	ArticleTask head = dispatcher.Begin(200 * 86400, 0, false, false);
	const Acquired lease = dispatcher.Acquire(head, 200 * 86400);
	BOOST_REQUIRE(lease.step == Step::Leased);

	ArticleTask member = dispatcher.Begin(0, 0, false, false);
	BOOST_CHECK(!dispatcher.Join(member, lease.serverId, 200 * 86400));
}

BOOST_AUTO_TEST_CASE(NntpDispatcher_JoinRefusesTaskFromOlderSnapshot)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	dispatcher.SetServers({Server(1, 0, 2)});
	ArticleTask head = dispatcher.Begin(NOW, 0, false, false);
	const Acquired lease = dispatcher.Acquire(head, NOW);
	ArticleTask member = dispatcher.Begin(NOW, 0, false, false);

	// A changed retention is a changed routing, so the task of the older snapshot is refused.
	dispatcher.SetServers({Server(1, 0, 2, false, 30)});
	BOOST_CHECK(!dispatcher.Join(member, lease.serverId, NOW));
}

// Acquire starts at the task's level and does not skip to a higher level while the lower one can still serve it,
// so a joined article must stay on the level Acquire would start from.
BOOST_AUTO_TEST_CASE(NntpDispatcher_JoinRefusesHigherLevelThanTaskStartsAt)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	dispatcher.SetServers({Server(1, 0, 0), Server(2, 1, 1)});
	ArticleTask head = dispatcher.Begin(NOW, 2, false, false);
	const Acquired lease = dispatcher.Acquire(head, NOW);
	BOOST_REQUIRE(lease.serverId == 2);

	ArticleTask member = dispatcher.Begin(NOW, 0, false, false);
	BOOST_CHECK(!dispatcher.Join(member, lease.serverId, NOW));
}

BOOST_AUTO_TEST_CASE(NntpDispatcher_JoinAcceptsSameGroupAsWantedServer)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	ServerView first = Server(1, 0, 1);
	ServerView second = Server(2, 0, 0);
	first.group = 7;
	second.group = 7;
	dispatcher.SetServers({first, second});
	ArticleTask head = dispatcher.Begin(NOW, 1, false, false);
	const Acquired lease = dispatcher.Acquire(head, NOW);
	BOOST_REQUIRE(lease.serverId == 1);

	ArticleTask member = dispatcher.Begin(NOW, 2, false, false);
	BOOST_CHECK(dispatcher.Join(member, lease.serverId, NOW));
}

// CanJoin answers what Join would decide without changing the task, so queue accounting can use it without side
// effects.
BOOST_AUTO_TEST_CASE(NntpDispatcher_CanJoinLeavesTaskUnchanged)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	dispatcher.SetServers({Server(1, 2, 1)});
	ArticleTask task = dispatcher.Begin(NOW, 1, false, false);

	BOOST_CHECK(dispatcher.CanJoin(task, 1, NOW));
	BOOST_CHECK_EQUAL(task.wantServerId, 1);

	ArticleTask joined = task;
	BOOST_REQUIRE(dispatcher.Join(joined, 1, NOW));
	BOOST_CHECK_EQUAL(joined.wantServerId, 1);
}

BOOST_AUTO_TEST_CASE(NntpDispatcher_CanJoinLeavesInactiveWantedServerToJoin)
{
	ServerView off = Server(1, -1, 1);
	off.active = false;
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	dispatcher.SetServers({off, Server(2, 0, 1)});
	ArticleTask task = dispatcher.Begin(NOW, 1, false, false);

	BOOST_CHECK(dispatcher.CanJoin(task, 2, NOW));
	BOOST_CHECK_EQUAL(task.wantServerId, 1);
	BOOST_CHECK(dispatcher.Join(task, 2, NOW));
	BOOST_CHECK_EQUAL(task.wantServerId, 0);
}

// Joining follows the same route as Acquire, including escalation past a quota-blocked level.
BOOST_AUTO_TEST_CASE(NntpDispatcher_JoinAcceptsEscalatedLevelAfterQuotaBlockedLevel)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	ServerView blocked = Server(1, 0, 0);
	blocked.active = false;
	blocked.quotaBlocked = true;
	dispatcher.SetServers({blocked, Server(2, 1, 1)});
	ArticleTask head = dispatcher.Begin(NOW, 0, false, false);
	const Acquired lease = dispatcher.Acquire(head, NOW);
	BOOST_REQUIRE(lease.step == Step::Leased && lease.serverId == 2);

	ArticleTask member = dispatcher.Begin(NOW, 0, false, false);
	BOOST_CHECK(dispatcher.Join(member, lease.serverId, NOW));
}

BOOST_AUTO_TEST_CASE(NntpDispatcher_CanJoinRefusesWhatJoinRefuses)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	dispatcher.SetServers({Server(1, 0, 2, false, 10), Server(2, 0, 1), Server(3, 1, 1)});
	ArticleTask task = dispatcher.Begin(NOW, 0, false, false);

	BOOST_CHECK(!dispatcher.CanJoin(task, 9, NOW));
	ArticleTask failed = task;
	failed.failedServers.push_back(1);
	BOOST_CHECK(!dispatcher.CanJoin(failed, 1, NOW));
	ArticleTask wanted = dispatcher.Begin(NOW, 2, false, false);
	BOOST_CHECK(!dispatcher.CanJoin(wanted, 1, NOW));
	BOOST_CHECK(!dispatcher.CanJoin(task, 3, NOW));
	BOOST_CHECK(!dispatcher.CanJoin(task, 1, NOW + 11 * 86400));

	dispatcher.SetAdmission(Admission{true, false, {}});
	BOOST_CHECK(!dispatcher.CanJoin(task, 1, NOW));
	ArticleTask forced = dispatcher.Begin(NOW, 0, true, false);
	BOOST_CHECK(dispatcher.CanJoin(forced, 1, NOW));
	dispatcher.SetAdmission(Admission{});

	dispatcher.SetServers({Server(1, 0, 2, false, 20)});
	BOOST_CHECK(!dispatcher.CanJoin(task, 1, NOW));
}

BOOST_AUTO_TEST_CASE(NntpDispatcher_JoinRefusesPausedArticleUnlessForced)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	dispatcher.SetServers({Server(1, 0, 2)});
	ArticleTask head = dispatcher.Begin(NOW, 0, false, false);
	const Acquired lease = dispatcher.Acquire(head, NOW);
	dispatcher.SetAdmission(Admission{true, false, {}});

	ArticleTask plain = dispatcher.Begin(NOW, 0, false, false);
	ArticleTask forced = dispatcher.Begin(NOW, 0, true, false);
	BOOST_CHECK(!dispatcher.Join(plain, lease.serverId, NOW));
	BOOST_CHECK(dispatcher.Join(forced, lease.serverId, NOW));
}

// A task begun on an older snapshot still returns the connection it holds; the new snapshot counts it as free.
BOOST_AUTO_TEST_CASE(NntpDispatcher_ReleaseConnectionOfOlderSnapshotReturnsCount)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	dispatcher.SetServers({Server(1, 0, 1)});
	ArticleTask oldTask = dispatcher.Begin(NOW, 0, false, false);
	const Acquired lease = dispatcher.Acquire(oldTask, NOW);
	dispatcher.SetServers({Server(1, 0, 1)});

	dispatcher.ReleaseConnection(lease.reservation, lease.serverId, true);
	ArticleTask next = dispatcher.Begin(NOW, 0, false, false);
	BOOST_CHECK(dispatcher.Acquire(next, NOW).step == Step::Leased);
}

// A blocked server is usable again only through a connection whose session is live.
BOOST_AUTO_TEST_CASE(NntpDispatcher_ReleaseConnectionWithoutLiveSessionKeepsBlockedServerUnusable)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	dispatcher.SetServers({Server(1, 0, 2)});
	ArticleTask first = dispatcher.Begin(NOW, 0, false, false);
	const Acquired lease = dispatcher.Acquire(first, NOW);
	BOOST_REQUIRE(lease.step == Step::Leased);
	dispatcher.DialFailed(lease.serverId, NOW);
	dispatcher.ReleaseConnection(lease.reservation, lease.serverId, false);

	ArticleTask second = dispatcher.Begin(NOW, 0, false, false);
	BOOST_CHECK(dispatcher.Acquire(second, NOW).step == Step::Wait);
}

BOOST_AUTO_TEST_CASE(NntpDispatcher_ReleaseConnectionWithLiveSessionUsesBlockedServer)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	dispatcher.SetServers({Server(1, 0, 2)});
	ArticleTask first = dispatcher.Begin(NOW, 0, false, false);
	const Acquired lease = dispatcher.Acquire(first, NOW);
	BOOST_REQUIRE(lease.step == Step::Leased);
	dispatcher.DialFailed(lease.serverId, NOW);
	dispatcher.ReleaseConnection(lease.reservation, lease.serverId, true);

	ArticleTask second = dispatcher.Begin(NOW, 0, false, false);
	BOOST_CHECK(dispatcher.Acquire(second, NOW).step == Step::Leased);
}

// A refused server is probed by one lease at a time: the lease that opens the probe is the only one admitted until
// the probe reports back, and the wait after a refusal is RETRY_INTERVAL, not zero.
BOOST_AUTO_TEST_CASE(NntpDispatcher_RefusedServerIsProbedOneDialAtATime)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 2);
	dispatcher.SetServers({Server(1, 0, 4)});
	ArticleTask refused = dispatcher.Begin(NOW, 0, false, false);
	const Acquired first = dispatcher.Acquire(refused, NOW);
	BOOST_REQUIRE(first.step == Step::Leased);
	dispatcher.DialFailed(first.serverId, NOW);
	dispatcher.ReleaseConnection(first.reservation, first.serverId, false);

	ArticleTask early = dispatcher.Begin(NOW, 0, false, false);
	BOOST_CHECK(dispatcher.Acquire(early, NOW).step == Step::Wait);

	const int64_t probeTime = NOW + RETRY_INTERVAL;
	ArticleTask probe = dispatcher.Begin(NOW, 0, false, false);
	BOOST_CHECK(dispatcher.Acquire(probe, probeTime).step == Step::Leased);
	ArticleTask second = dispatcher.Begin(NOW, 0, false, false);
	BOOST_CHECK(dispatcher.Acquire(second, probeTime).step == Step::Wait);
}

// A probe lease that ends without a dial outcome (cancelled before the dial) releases the server: the next probe is
// admitted when the wait it set has passed, not when the probe would have expired.
BOOST_AUTO_TEST_CASE(NntpDispatcher_ProbeReleasedWithoutOutcomeDoesNotWedgeServer)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 2);
	dispatcher.SetServers({Server(1, 0, 4)});
	ArticleTask refused = dispatcher.Begin(NOW, 0, false, false);
	const Acquired first = dispatcher.Acquire(refused, NOW);
	BOOST_REQUIRE(first.step == Step::Leased);
	dispatcher.DialFailed(first.serverId, NOW);
	dispatcher.ReleaseConnection(first.reservation, first.serverId, false);

	const int64_t probeTime = NOW + RETRY_INTERVAL;
	ArticleTask probe = dispatcher.Begin(NOW, 0, false, false);
	const Acquired probeLease = dispatcher.Acquire(probe, probeTime);
	BOOST_REQUIRE(probeLease.step == Step::Leased);
	BOOST_REQUIRE(probeLease.reservation.probing);
	dispatcher.ReleaseConnection(probeLease.reservation, probeLease.serverId, false);

	ArticleTask next = dispatcher.Begin(NOW, 0, false, false);
	BOOST_CHECK(dispatcher.Acquire(next, probeTime + RETRY_INTERVAL - 1).step == Step::Wait);
	BOOST_CHECK(dispatcher.Acquire(next, probeTime + RETRY_INTERVAL).step == Step::Leased);
}

// Settle must keep the article's retries and server: an article that was not sent has not failed.
BOOST_AUTO_TEST_CASE(NntpDispatcher_NotAttemptedKeepsRetriesAndServer)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 2);
	dispatcher.SetServers({Server(1, 0, 1)});
	ArticleTask task = dispatcher.Begin(NOW, 1, false, false);
	const Acquired lease = dispatcher.Acquire(task, NOW);
	BOOST_REQUIRE(lease.step == Step::Leased);

	BOOST_CHECK(dispatcher.Settle(task, lease.serverId, Outcome::NotAttempted, NOW) == Step::Continue);
	BOOST_CHECK(task.remainedRetries == 2 && task.failedServers.empty());
	BOOST_CHECK(dispatcher.Settle(task, lease.serverId, Outcome::Failed, NOW) == Step::Continue);
	BOOST_CHECK(task.remainedRetries == 1);
	BOOST_CHECK(task.wantServerId == 1);
}

namespace
{

// Leases the server the dispatcher chooses and ends the attempt with a fault. The time moves on far enough for the
// pacing after a failed session never to hold the next one back.
Step Fault(NntpDispatcher& dispatcher, ArticleTask& task, int64_t& now, int expectedServer)
{
	now += RETRY_INTERVAL * ServerGate::MAX_BACKOFF;
	const Acquired lease = dispatcher.Acquire(task, now);
	BOOST_REQUIRE(lease.step == Step::Leased);
	BOOST_REQUIRE_EQUAL(lease.serverId, expectedServer);
	dispatcher.DialFailed(lease.serverId, now);
	return ReleaseTask(dispatcher, task, lease, Outcome::ServerFault, now);
}

// Another article gets an answer from the server.
void Answer(NntpDispatcher& dispatcher, int64_t& now, int expectedServer, Outcome outcome)
{
	now += RETRY_INTERVAL * ServerGate::MAX_BACKOFF;
	ArticleTask other = dispatcher.Begin(NOW, 0, false, false);
	const Acquired lease = dispatcher.Acquire(other, now);
	BOOST_REQUIRE(lease.step == Step::Leased);
	BOOST_REQUIRE_EQUAL(lease.serverId, expectedServer);
	ReleaseTask(dispatcher, other, lease, outcome, now);
}

} // namespace

// With a backup server the article does not insist on a server that always drops the connection for it.
BOOST_AUTO_TEST_CASE(NntpDispatcher_ServerFaultsMoveTheArticleToTheBackup)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	dispatcher.SetServers({Server(1, 0, 1), Server(2, 1, 1)});
	ArticleTask task = dispatcher.Begin(NOW, 0, false, false);
	int64_t now = NOW;

	for (int i = 0; i < MAX_SERVER_FAULTS; ++i)
	{
		BOOST_CHECK(Fault(dispatcher, task, now, 1) == Step::Continue);
	}
	const Acquired lease = dispatcher.Acquire(task, now);
	BOOST_REQUIRE(lease.step == Step::Leased);
	BOOST_CHECK_EQUAL(lease.serverId, 2);
	BOOST_CHECK(ReleaseTask(dispatcher, task, lease, Outcome::Finished, now) == Step::Finished);
}

// The only server works for all other articles: the article is the reason, so it fails.
BOOST_AUTO_TEST_CASE(NntpDispatcher_ServerFaultsFailTheArticleWhenTheServerWorksOtherwise)
{
	for (const Outcome answer : {Outcome::Finished, Outcome::NotFound, Outcome::Failed})
	{
		NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
		dispatcher.SetServers({Server(1, 0, 1)});
		ArticleTask task = dispatcher.Begin(NOW, 0, false, false);
		int64_t now = NOW;

		for (int i = 1; i < MAX_SERVER_FAULTS; ++i)
		{
			Answer(dispatcher, now, 1, answer);
			BOOST_CHECK(Fault(dispatcher, task, now, 1) == Step::Continue);
		}
		Answer(dispatcher, now, 1, answer);
		BOOST_CHECK(Fault(dispatcher, task, now, 1) == Step::Failed);
	}
}

// Nothing works on the only server: that is an outage. The article waits OUTAGE_PATIENCE, however many faults it gets
// in that time, but not forever.
BOOST_AUTO_TEST_CASE(NntpDispatcher_ServerFaultsInAnOutageAreToleratedForAWhile)
{
	// no pacing, so the test decides the time of every fault
	NntpDispatcher dispatcher(0, 1);
	dispatcher.SetServers({Server(1, 0, 1)});
	ArticleTask task = dispatcher.Begin(NOW, 0, false, false);

	// An answer before the outage counts once and does not make the later faults the article's.
	int64_t before = NOW;
	Answer(dispatcher, before, 1, Outcome::Finished);

	const auto fault = [&](int64_t now)
	{
		const Acquired lease = dispatcher.Acquire(task, now);
		BOOST_REQUIRE(lease.step == Step::Leased);
		return ReleaseTask(dispatcher, task, lease, Outcome::ServerFault, now);
	};
	for (int64_t second = 0; second < OUTAGE_PATIENCE; second += 10)
	{
		BOOST_CHECK(fault(NOW + second) == Step::Continue);
	}
	BOOST_CHECK(fault(NOW + OUTAGE_PATIENCE) == Step::Failed);
}

// Two servers of one level that both drop the connection: the count does not start again with every change of the
// server, so the article comes to an end.
BOOST_AUTO_TEST_CASE(NntpDispatcher_ServerFaultsOnAllServersEnd)
{
	NntpDispatcher dispatcher(0, 1);
	dispatcher.SetServers({Server(1, 0, 1), Server(2, 0, 1)});
	ArticleTask task = dispatcher.Begin(NOW, 0, false, false);
	int64_t now = NOW;

	for (Step step = Step::Continue; step == Step::Continue; now += 10)
	{
		BOOST_REQUIRE_LE(now, NOW + 2 * OUTAGE_PATIENCE);
		const Acquired lease = dispatcher.Acquire(task, now);
		BOOST_REQUIRE(lease.step == Step::Leased);
		step = ReleaseTask(dispatcher, task, lease, Outcome::ServerFault, now);
	}
	BOOST_CHECK_EQUAL(task.failedServers.size(), 2U);
}

// A connection-limit answer keeps the article's retries up to MAX_LIMIT_REFUSALS in a row; the next one is charged.
// A charged failure resets the run, so the next refusals are free again.
BOOST_AUTO_TEST_CASE(NntpDispatcher_ConnectionLimitChargedAfterCap)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 2);
	dispatcher.SetServers({Server(1, 0, 1)});
	ArticleTask task = dispatcher.Begin(NOW, 1, false, false);
	const Acquired lease = dispatcher.Acquire(task, NOW);
	BOOST_REQUIRE(lease.step == Step::Leased);

	for (int i = 0; i < MAX_LIMIT_REFUSALS; ++i)
	{
		BOOST_CHECK(dispatcher.Settle(task, lease.serverId, Outcome::ConnectionLimited, NOW) == Step::Continue);
	}
	BOOST_CHECK_EQUAL(task.remainedRetries, 2);

	BOOST_CHECK(dispatcher.Settle(task, lease.serverId, Outcome::Failed, NOW) == Step::Continue);
	BOOST_CHECK_EQUAL(task.remainedRetries, 1);

	for (int i = 0; i < MAX_LIMIT_REFUSALS; ++i)
	{
		BOOST_CHECK(dispatcher.Settle(task, lease.serverId, Outcome::ConnectionLimited, NOW) == Step::Continue);
	}
	BOOST_CHECK_EQUAL(task.remainedRetries, 1);
}

// A server-list change restarts the waiting article, which must stay held with its file.
BOOST_AUTO_TEST_CASE(NntpDispatcher_HeldFileStaysHeldAfterServerListChange)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	dispatcher.SetServers({Server(1, 0, 1)});
	dispatcher.SetAdmission({false, false, {7}});
	ArticleTask task = dispatcher.Begin(NOW, 0, false, false);
	task.fileId = 7;
	dispatcher.SetServers({Server(1, 0, 1), Server(2, 0, 1)});

	BOOST_CHECK(dispatcher.Acquire(task, NOW).step == Step::Retry);
	BOOST_CHECK_EQUAL(task.fileId, 7);
}

// Admission matrix: a pause holds every article but the forced ones, a temporary pause holds all but the extra
// priority ones, and a held file holds every article of its file, forced or not.
BOOST_AUTO_TEST_CASE(NntpDispatcher_AdmissionMatrix)
{
	NntpDispatcher dispatcher(60, 3);
	ArticleTask plain;
	plain.fileId = 1;
	ArticleTask forced = plain;
	forced.force = true;
	ArticleTask extra = plain;
	extra.extraPriority = true;
	ArticleTask otherFile = plain;
	otherFile.fileId = 2;

	dispatcher.SetAdmission({false, false, {}});
	BOOST_CHECK(dispatcher.Admits(plain) && dispatcher.Admits(forced) && dispatcher.Admits(extra));

	dispatcher.SetAdmission({true, false, {}});
	BOOST_CHECK(!dispatcher.Admits(plain) && !dispatcher.Admits(extra));
	BOOST_CHECK(dispatcher.Admits(forced));

	dispatcher.SetAdmission({false, true, {}});
	BOOST_CHECK(!dispatcher.Admits(plain) && !dispatcher.Admits(forced));
	BOOST_CHECK(dispatcher.Admits(extra));

	dispatcher.SetAdmission({false, false, {1}});
	BOOST_CHECK(!dispatcher.Admits(plain) && !dispatcher.Admits(forced) && !dispatcher.Admits(extra));
	BOOST_CHECK(dispatcher.Admits(otherFile));

	dispatcher.SetAdmission({true, true, {1}});
	BOOST_CHECK(!dispatcher.Admits(forced) && !dispatcher.Admits(otherFile));
}

// The Direct Rename probe of a held file is admitted, the other articles of that file are not: the probe's hash is
// what unpauses the pars. A pause still holds the probe.
BOOST_AUTO_TEST_CASE(NntpDispatcher_ProbeOfHeldFileIsAdmitted)
{
	NntpDispatcher dispatcher(60, 3);
	ArticleTask plain;
	plain.fileId = 1;
	ArticleTask probe = plain;
	probe.directRenameProbe = true;

	dispatcher.SetAdmission({false, false, {1}});
	BOOST_CHECK(!dispatcher.Admits(plain));
	BOOST_CHECK(dispatcher.Admits(probe));

	dispatcher.SetAdmission({true, false, {1}});
	BOOST_CHECK(!dispatcher.Admits(probe));
}

// A server-list change restarts the probe on the new list: it must stay admitted, or the hold returns with it.
BOOST_AUTO_TEST_CASE(NntpDispatcher_ProbeOfHeldFileStaysAdmittedAfterServerListChange)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	dispatcher.SetServers({Server(1, 0, 1)});
	dispatcher.SetAdmission({false, false, {7}});
	ArticleTask task = dispatcher.Begin(NOW, 0, false, false);
	task.fileId = 7;
	task.directRenameProbe = true;
	dispatcher.SetServers({Server(1, 0, 1), Server(2, 0, 1)});

	BOOST_CHECK(dispatcher.Acquire(task, NOW).step == Step::Leased);
	BOOST_CHECK(task.directRenameProbe);
}

// A quota-blocked desired server stays desired: the article waits for it instead of going to another server.
// Joining targets the first eligible route level, so a higher-level server is refused while a lower level can serve.
BOOST_AUTO_TEST_CASE(NntpDispatcher_JoinRefusesHigherLevelWhileLowerLevelIsUsable)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	dispatcher.SetServers({Server(1, 0, 1), Server(2, 1, 1)});
	ArticleTask head = dispatcher.Begin(NOW, 2, false, false);
	const Acquired lease = dispatcher.Acquire(head, NOW);
	BOOST_REQUIRE(lease.step == Step::Leased && lease.serverId == 2);

	ArticleTask member = dispatcher.Begin(NOW, 0, false, false);
	BOOST_CHECK(!dispatcher.Join(member, lease.serverId, NOW));
}

BOOST_AUTO_TEST_CASE(NntpDispatcher_QuotaBlockedWantedServerWaitsInsteadOfSubstituting)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 3);
	ServerView blocked = Server(1, 0, 0);
	blocked.active = false;
	blocked.quotaBlocked = true;
	dispatcher.SetServers({blocked, Server(3, 0, 1)});
	ArticleTask task = dispatcher.Begin(NOW, 1, false, false);

	BOOST_CHECK(dispatcher.Acquire(task, NOW).step == Step::Wait);
}

// Leases in flight when a quota flips a server to 0 connections still count when it comes back.
BOOST_AUTO_TEST_CASE(NntpDispatcher_LeaseSurvivesQuotaFlipWithoutOversubscribing)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	dispatcher.SetServers({Server(1, 0, 2)});
	ArticleTask task = dispatcher.Begin(NOW, 0, false, false);
	const Acquired lease = dispatcher.Acquire(task, NOW);
	BOOST_REQUIRE(lease.step == Step::Leased);

	ServerView blocked = Server(1, 0, 0);
	blocked.active = false;
	dispatcher.SetServers({blocked});
	dispatcher.SetServers({Server(1, 0, 2)});
	BOOST_CHECK_EQUAL(dispatcher.InUse(1), 1);

	ArticleTask second = dispatcher.Begin(NOW, 0, false, false);
	BOOST_CHECK(dispatcher.Acquire(second, NOW).step == Step::Leased);
	BOOST_CHECK(dispatcher.Acquire(second, NOW).step == Step::Wait);
}

// A deactivated server is used again once Activate puts it back; a quota-blocked one stays out.
BOOST_AUTO_TEST_CASE(NntpDispatcher_ActivateRestoresDeactivatedServer)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	dispatcher.SetServers({Server(1, 0, 1)});
	dispatcher.Deactivate(1);
	dispatcher.Activate(1);
	ArticleTask task = dispatcher.Begin(NOW, 0, false, false);
	BOOST_CHECK(dispatcher.Acquire(task, NOW).step == Step::Leased);
}

BOOST_AUTO_TEST_CASE(NntpDispatcher_ActivateKeepsQuotaBlockedServerOut)
{
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	ServerView blocked = Server(1, 0, 1);
	blocked.active = false;
	blocked.quotaBlocked = true;
	dispatcher.SetServers({blocked});
	dispatcher.Activate(1);
	ArticleTask task = dispatcher.Begin(NOW, 0, false, false);
	BOOST_CHECK(dispatcher.Acquire(task, NOW).step != Step::Leased);
}

BOOST_AUTO_TEST_SUITE_END()
