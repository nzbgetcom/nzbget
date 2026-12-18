/*
 *  This file is part of nzbget. See <https://nzbget.com>.
 *
 *  Copyright (C) 2016 Andrey Prygunkov <hugbug@users.sourceforge.net>
 *  Copyright (C) 2025-2026 Denis <denis@nzbget.com>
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
 *  along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */


#include "nzbget.h"

#include <boost/test/unit_test.hpp>
#include "ServerPool.h"
#include "Options.h"
#include "DiskState.h"

BOOST_AUTO_TEST_SUITE(NNTPTest)

void AddTestServer(ServerPool* pool, int id, bool active, int level, bool optional, int group, int connections)
{
	pool->AddServer(std::make_unique<NewsServer>(id, active, nullptr, "", 119, 0,
		"", "", false, false, nullptr, connections, 0, level, group, optional, Options::cvStrict));
}

void TestBlockServers(int group)
{
	ServerVolume::VolumeArray arr;
	ServerPool pool;
	AddTestServer(&pool, 1, true, 0, false, group, 2);
	AddTestServer(&pool, 2, true, 0, false, group, 2);
	AddTestServer(&pool, 3, true, 1, false, 0, 2);
	pool.InitConnections();
	pool.SetRetryInterval(60);

	NewsServer* serv1 = pool.GetServers()->at(0).get();
	pool.BlockServer(serv1);

	NntpConnection* con1 = pool.GetConnection(0, nullptr, nullptr);
	NntpConnection* con2 = pool.GetConnection(0, nullptr, nullptr);
	NntpConnection* con3 = pool.GetConnection(0, nullptr, nullptr);
	NntpConnection* con4 = pool.GetConnection(0, nullptr, nullptr);
	BOOST_CHECK(con1 != nullptr);
	BOOST_CHECK(con2 != nullptr);
	BOOST_CHECK(con3 == nullptr);
	BOOST_CHECK(con4 == nullptr);
	BOOST_CHECK(con2->GetNewsServer()->GetLevel() == 0);

	if (con1) pool.FreeConnection(con1, false);
	if (con2) pool.FreeConnection(con2, false);
}


void TestOptionalBlockServers(int group)
{
	ServerPool pool;
	AddTestServer(&pool, 1, true, 0, true, group, 2);
	AddTestServer(&pool, 2, true, 0, true, group, 2);
	AddTestServer(&pool, 3, true, 1, false, 0, 2);
	pool.InitConnections();
	pool.SetRetryInterval(60);

	NewsServer* serv1 = pool.GetServers()->at(0).get();
	NewsServer* serv2 = pool.GetServers()->at(1).get();
	pool.BlockServer(serv1);
	pool.BlockServer(serv2);

	NntpConnection* con1 = pool.GetConnection(0, nullptr, nullptr);
	NntpConnection* con2 = pool.GetConnection(0, nullptr, nullptr);
	NntpConnection* con3 = pool.GetConnection(0, nullptr, nullptr);
	NntpConnection* con4 = pool.GetConnection(0, nullptr, nullptr);

	// all servers on level 0 are optional and blocked;
	// we should get a connection from level-1 server (server 3)
	BOOST_CHECK(con1 != nullptr);
	BOOST_CHECK(con2 != nullptr);
	BOOST_CHECK(con3 == nullptr);
	BOOST_CHECK(con4 == nullptr);
	BOOST_CHECK(con1->GetNewsServer()->GetLevel() == 1);
	BOOST_CHECK(con2->GetNewsServer()->GetLevel() == 1);
}

void TestBlockOptionalAndNonOptionalServers(int group)
{
	ServerPool pool;
	AddTestServer(&pool, 1, true, 0, true, group, 2);
	AddTestServer(&pool, 2, true, 0, false, group, 2);
	AddTestServer(&pool, 3, true, 1, false, 0, 2);
	pool.InitConnections();
	pool.SetRetryInterval(60);

	NewsServer* serv1 = pool.GetServers()->at(0).get();
	NewsServer* serv2 = pool.GetServers()->at(1).get();
	pool.BlockServer(serv1);
	pool.BlockServer(serv2);

	NntpConnection* con1 = pool.GetConnection(0, nullptr, nullptr);
	NntpConnection* con2 = pool.GetConnection(0, nullptr, nullptr);
	NntpConnection* con3 = pool.GetConnection(0, nullptr, nullptr);
	NntpConnection* con4 = pool.GetConnection(0, nullptr, nullptr);

	// all servers on level 0 are blocked but one of them is non-optional
	// we should NOT get any connections
	BOOST_CHECK(con1 == nullptr);
	BOOST_CHECK(con2 == nullptr);
	BOOST_CHECK(con3 == nullptr);
	BOOST_CHECK(con4 == nullptr);
}

BOOST_AUTO_TEST_CASE(SimpleLevelsTest)
{
	ServerPool pool;
	AddTestServer(&pool, 1, true, 2, false, 0, 2);
	pool.InitConnections();
	BOOST_CHECK(pool.GetMaxNormLevel() == 0);

	AddTestServer(&pool, 2, true, 10, false, 0, 3);
	pool.InitConnections();
	BOOST_CHECK(pool.GetMaxNormLevel() == 1);

	NntpConnection* con1 = pool.GetConnection(0, nullptr, nullptr);
	NntpConnection* con2 = pool.GetConnection(0, nullptr, nullptr);
	NntpConnection* con3 = pool.GetConnection(0, nullptr, nullptr);
	BOOST_CHECK(con1 != nullptr);
	BOOST_CHECK(con2 != nullptr);
	BOOST_CHECK(con3 == nullptr);

	pool.FreeConnection(con1, false);
	con3 = pool.GetConnection(0, nullptr, nullptr);
	BOOST_CHECK(con3 != nullptr);

	con1 = pool.GetConnection(1, nullptr, nullptr);
	con2 = pool.GetConnection(1, nullptr, nullptr);
	con3 = pool.GetConnection(1, nullptr, nullptr);
	NntpConnection* con4 = pool.GetConnection(1, nullptr, nullptr);
	BOOST_CHECK(con1 != nullptr);
	BOOST_CHECK(con2 != nullptr);
	BOOST_CHECK(con3 != nullptr);
	BOOST_CHECK(con4 == nullptr);
}

BOOST_AUTO_TEST_CASE(WantServerTest)
{
	ServerPool pool;
	AddTestServer(&pool, 1, true, 0, false, 0, 2);
	// decoys: a spare connection on the same level and on the next level
	AddTestServer(&pool, 2, true, 0, false, 0, 1);
	AddTestServer(&pool, 3, true, 1, false, 0, 3);
	pool.InitConnections();

	NewsServer* serv1 = pool.GetServers()->at(0).get();

	NntpConnection* con1 = pool.GetConnection(0, serv1, nullptr);
	NntpConnection* con2 = pool.GetConnection(0, serv1, nullptr);
	BOOST_REQUIRE(con1 != nullptr);
	BOOST_REQUIRE(con2 != nullptr);
	BOOST_CHECK(con1->GetNewsServer() == serv1);
	BOOST_CHECK(con2->GetNewsServer() == serv1);

	// server 1 is exhausted; neither decoy may be substituted for it
	BOOST_CHECK(pool.GetConnection(0, serv1, nullptr) == nullptr);

	// the decoys were in fact available, so the nullptr above came from the
	// wanted-server restriction and not from an empty pool
	NntpConnection* con3 = pool.GetConnection(0, nullptr, nullptr);
	BOOST_REQUIRE(con3 != nullptr);
	BOOST_CHECK(con3->GetNewsServer() != serv1);
}

BOOST_AUTO_TEST_CASE(ActiveOnOffTest)
{
	ServerPool pool;
	AddTestServer(&pool, 1, true, 0, false, 0, 2);
	AddTestServer(&pool, 2, true, 0, false, 0, 1);
	pool.InitConnections();

	NntpConnection* con1 = pool.GetConnection(0, nullptr, nullptr);
	NntpConnection* con2 = pool.GetConnection(0, nullptr, nullptr);
	NntpConnection* con3 = pool.GetConnection(0, nullptr, nullptr);
	NntpConnection* con4 = pool.GetConnection(0, nullptr, nullptr);
	BOOST_TEST(con1 != nullptr);
	BOOST_TEST(con2 != nullptr);
	BOOST_TEST(con3 != nullptr);
	BOOST_TEST(con4 == nullptr);

	pool.FreeConnection(con1, false);
	pool.FreeConnection(con2, false);
	pool.FreeConnection(con3, false);

	BOOST_CHECK(pool.GetGeneration() == 1);

	NewsServer* serv1 = pool.GetServers()->at(0).get();
	serv1->SetActive(false);
	pool.Changed();
	BOOST_CHECK(pool.GetGeneration() == 2);

	con1 = pool.GetConnection(0, nullptr, nullptr);
	con2 = pool.GetConnection(0, nullptr, nullptr);
	con3 = pool.GetConnection(0, nullptr, nullptr);
	BOOST_CHECK(con1 != nullptr);
	BOOST_CHECK(con2 == nullptr);
	BOOST_CHECK(con3 == nullptr);
}

BOOST_AUTO_TEST_CASE(IgnoreServersTest)
{
	ServerPool pool;
	AddTestServer(&pool, 1, true, 0, false, 0, 2);
	AddTestServer(&pool, 2, true, 0, false, 0, 2);
	pool.InitConnections();

	NewsServer* serv1 = pool.GetServers()->at(0).get();
	ServerPool::RawServerList ignoreServers;
	ignoreServers.push_back(serv1);

	NntpConnection* con1 = pool.GetConnection(0, nullptr, &ignoreServers);
	NntpConnection* con2 = pool.GetConnection(0, nullptr, &ignoreServers);
	NntpConnection* con3 = pool.GetConnection(0, nullptr, &ignoreServers);
	NntpConnection* con4 = pool.GetConnection(0, nullptr, &ignoreServers);

	BOOST_CHECK(con1 != nullptr);
	BOOST_CHECK(con2 != nullptr);
	BOOST_CHECK(con3 == nullptr);
	BOOST_CHECK(con4 == nullptr);
}

BOOST_AUTO_TEST_CASE(IgnoreServersGroupedTest)
{
	ServerPool pool;
	AddTestServer(&pool, 1, true, 0, false, 1, 2);
	AddTestServer(&pool, 2, true, 0, false, 1, 2);
	pool.InitConnections();

	NewsServer* serv1 = pool.GetServers()->at(0).get();
	ServerPool::RawServerList ignoreServers;
	ignoreServers.push_back(serv1);

	NntpConnection* con1 = pool.GetConnection(0, nullptr, &ignoreServers);
	NntpConnection* con2 = pool.GetConnection(0, nullptr, &ignoreServers);
	NntpConnection* con3 = pool.GetConnection(0, nullptr, &ignoreServers);
	NntpConnection* con4 = pool.GetConnection(0, nullptr, &ignoreServers);
	BOOST_CHECK(con1 == nullptr);
	BOOST_CHECK(con2 == nullptr);
	BOOST_CHECK(con3 == nullptr);
	BOOST_CHECK(con4 == nullptr);

	AddTestServer(&pool, 3, true, 0, false, 2, 2);
	pool.InitConnections();

	con1 = pool.GetConnection(0, nullptr, &ignoreServers);
	con2 = pool.GetConnection(0, nullptr, &ignoreServers);
	con3 = pool.GetConnection(0, nullptr, &ignoreServers);
	BOOST_CHECK(con1 != nullptr);
	BOOST_CHECK(con2 != nullptr);
	BOOST_CHECK(con3 == nullptr);
}

BOOST_AUTO_TEST_CASE(BlockServersUngroupedTest)
{
	TestBlockServers(0);
}

BOOST_AUTO_TEST_CASE(BlockServersGroupedTest)
{
	TestBlockServers(1);
}

BOOST_AUTO_TEST_CASE(BlockOptionalServersUngroupedTest)
{
	TestOptionalBlockServers(0);
}

BOOST_AUTO_TEST_CASE(BlockOptionalServersGrouped)
{
	TestOptionalBlockServers(1);
}

BOOST_AUTO_TEST_CASE(BlockOptionalAndNonOptionalServersUngroupedTest)
{
	TestBlockOptionalAndNonOptionalServers(0);
}

BOOST_AUTO_TEST_CASE(BlockOptionalAndNonOptionalServersGroupedTest)
{
	TestBlockOptionalAndNonOptionalServers(1);
}

BOOST_AUTO_TEST_CASE(SpeedTestServerSelection)
{
	ServerPool pool;
	// Level 1, connections=1, id=1
	AddTestServer(&pool, 1, true, 1, false, 0, 1);
	// Level 2, connections=1, id=2
	AddTestServer(&pool, 2, true, 2, false, 0, 1);
	pool.InitConnections();

	NewsServer* serv1 = pool.GetServers()->at(0).get();

	// Consume the connection for Server 1
	NntpConnection* con1 = pool.GetConnection(0, serv1, nullptr);
	BOOST_CHECK(con1 != nullptr);
	BOOST_CHECK(con1->GetNewsServer() == serv1);

	// Verify that pool.GetConnection(0, serv1, nullptr) returns nullptr (since Server 1 is busy)
	NntpConnection* con2 = pool.GetConnection(0, serv1, nullptr);
	BOOST_CHECK(con2 == nullptr);
}


BOOST_AUTO_TEST_CASE(VerifyNormLevelCorrectness)
{
	ServerPool pool;
	// Create a server with a high level (5)
	AddTestServer(&pool, 1, true, 5, false, 0, 1);
	pool.InitConnections();

	NewsServer* server = pool.GetServers()->at(0).get();
	
	// Check that it normalized to 0
	BOOST_CHECK_EQUAL(server->GetNormLevel(), 0);

	// Check that the connection is found using NormLevel (0)
	NntpConnection* con = pool.GetConnection(server->GetNormLevel(), server, nullptr);
	BOOST_CHECK(con != nullptr);
	
	if (con) pool.FreeConnection(con, false);
}

BOOST_AUTO_TEST_CASE(ServerQuotaReachedTest)
{
	ServerPool pool;
	AddTestServer(&pool, 1, true, 0, false, 0, 2);
	AddTestServer(&pool, 2, true, 1, false, 0, 1);
	pool.InitConnections();

	NewsServer* serv1 = pool.GetServers()->at(0).get();
	NewsServer* serv2 = pool.GetServers()->at(1).get();
	serv1->SetQuota(500);

	// Initially quota is not reached: level 0 has 2 connections from serv1
	NntpConnection* con1 = pool.GetConnection(0, nullptr, nullptr);
	NntpConnection* con2 = pool.GetConnection(0, nullptr, nullptr);
	BOOST_REQUIRE(con1 != nullptr);
	BOOST_REQUIRE(con2 != nullptr);
	BOOST_CHECK(con1->GetNewsServer() == serv1);
	BOOST_CHECK(con2->GetNewsServer() == serv1);
	pool.FreeConnection(con1, false);
	pool.FreeConnection(con2, false);

	// Reach quota on serv1 and re-init pool
	serv1->SetQuotaReached(true);
	pool.Changed();

	// Requesting serv1 specifically must not substitute serv2
	BOOST_CHECK(pool.GetConnection(0, serv1, nullptr) == nullptr);
	// Requesting a level-0 connection with no wantServer must fail over to level-1 serv2
	NntpConnection* conFallback = pool.GetConnection(0, nullptr, nullptr);
	BOOST_REQUIRE(conFallback != nullptr);
	BOOST_CHECK(conFallback->GetNewsServer() == serv2);
	// Once serv2's single connection is busy, another request must return nullptr
	BOOST_CHECK(pool.GetConnection(0, nullptr, nullptr) == nullptr);
	pool.FreeConnection(conFallback, false);

	// Lifting quota restores serv1 connections on level 0
	serv1->SetQuotaReached(false);
	pool.Changed();
	NntpConnection* conRestored = pool.GetConnection(0, nullptr, nullptr);
	BOOST_REQUIRE(conRestored != nullptr);
	BOOST_CHECK(conRestored->GetNewsServer() == serv1);
	pool.FreeConnection(conRestored, false);
}

BOOST_AUTO_TEST_CASE(ServerQuotaPartialLevelTest)
{
	ServerPool pool;
	AddTestServer(&pool, 1, true, 0, false, 0, 2);
	AddTestServer(&pool, 2, true, 0, false, 0, 2);
	AddTestServer(&pool, 3, true, 1, false, 0, 2);
	pool.InitConnections();

	NewsServer* serv1 = pool.GetServers()->at(0).get();
	NewsServer* serv2 = pool.GetServers()->at(1).get();

	// Only serv1 reaches quota on level 0; serv2 remains active on level 0
	serv1->SetQuotaReached(true);
	pool.Changed();

	NntpConnection* con1 = pool.GetConnection(0, nullptr, nullptr);
	NntpConnection* con2 = pool.GetConnection(0, nullptr, nullptr);
	BOOST_REQUIRE(con1 != nullptr);
	BOOST_REQUIRE(con2 != nullptr);
	BOOST_CHECK(con1->GetNewsServer() == serv2);
	BOOST_CHECK(con2->GetNewsServer() == serv2);

	// Both connections on serv2 are busy; must wait on level 0 instead of jumping to level 1
	BOOST_CHECK(pool.GetConnection(0, nullptr, nullptr) == nullptr);

	pool.FreeConnection(con1, false);
	pool.FreeConnection(con2, false);
}

BOOST_AUTO_TEST_CASE(ServerQuotaAllExhaustedTest)
{
	ServerPool pool;
	AddTestServer(&pool, 1, true, 0, false, 0, 2);
	AddTestServer(&pool, 2, true, 1, false, 0, 2);
	pool.InitConnections();

	NewsServer* serv1 = pool.GetServers()->at(0).get();
	NewsServer* serv2 = pool.GetServers()->at(1).get();

	serv1->SetQuotaReached(true);
	serv2->SetQuotaReached(true);
	pool.Changed();

	BOOST_CHECK(pool.GetConnection(0, nullptr, nullptr) == nullptr);
	BOOST_CHECK(pool.GetConnection(-1, nullptr, nullptr) == nullptr);
}

BOOST_AUTO_TEST_CASE(ServerQuotaDoesNotBypassInactiveLevel0Test)
{
	ServerPool pool;
	AddTestServer(&pool, 1, false, 0, false, 0, 2);
	AddTestServer(&pool, 2, true, 1, false, 0, 2);
	pool.InitConnections();

	// Manually deactivated level-0 server must still prevent backup level-1 from acting as main
	BOOST_CHECK(pool.GetConnection(0, nullptr, nullptr) == nullptr);
}

BOOST_AUTO_TEST_CASE(ServerQuotaMidDownloadFailoverTest)
{
	ServerPool pool;
	AddTestServer(&pool, 1, true, 0, false, 0, 2);
	AddTestServer(&pool, 2, true, 1, false, 0, 1);
	AddTestServer(&pool, 3, true, 2, false, 0, 1);
	pool.InitConnections();

	NewsServer* serv1 = pool.GetServers()->at(0).get();
	NewsServer* serv2 = pool.GetServers()->at(1).get();
	NewsServer* serv3 = pool.GetServers()->at(2).get();

	// Simulate an in-flight download on level-0 serv1
	NntpConnection* inFlight = pool.GetConnection(0, nullptr, nullptr);
	BOOST_REQUIRE(inFlight != nullptr);
	BOOST_CHECK(inFlight->GetNewsServer() == serv1);

	// serv1 reaches quota mid-download
	serv1->SetQuotaReached(true);
	pool.Changed();

	// New download requests immediately fail over to level-1 serv2
	NntpConnection* conL1 = pool.GetConnection(0, nullptr, nullptr);
	BOOST_REQUIRE(conL1 != nullptr);
	BOOST_CHECK(conL1->GetNewsServer() == serv2);

	// Freeing the old in-flight serv1 connection must not re-enable serv1
	pool.FreeConnection(inFlight, true);
	// serv2's single connection is busy -> must wait on level 1, not jump to level 2
	BOOST_CHECK(pool.GetConnection(0, nullptr, nullptr) == nullptr);
	pool.FreeConnection(conL1, true);

	// When level-1 serv2 also reaches quota, requests advance to level-2 serv3
	serv2->SetQuotaReached(true);
	pool.Changed();

	NntpConnection* conL2 = pool.GetConnection(0, nullptr, nullptr);
	BOOST_REQUIRE(conL2 != nullptr);
	BOOST_CHECK(conL2->GetNewsServer() == serv3);
	pool.FreeConnection(conL2, true);
}

BOOST_AUTO_TEST_SUITE_END()
