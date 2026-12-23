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
#include "daemon/network/nntp/NntpComponent.h"
#include "Options.h"

BOOST_AUTO_TEST_SUITE(NNTPTest)

void AddTestServer(ServerPool* pool, int id, bool active, int level, bool optional, int group, int connections)
{
	pool->AddServer(std::make_unique<NewsServer>(id, active, nullptr, "", 119, 0, 0, "", "", false, false, nullptr,
												 connections, 0, level, group, optional, Options::cvStrict));
}

BOOST_AUTO_TEST_CASE(NormLevelStartsAtZeroForHighestLevel)
{
	ServerPool pool;
	AddTestServer(&pool, 1, true, 5, false, 0, 1);
	pool.NormalizeLevels();

	BOOST_CHECK_EQUAL(pool.GetServers()->at(0)->GetNormLevel(), 0);
}

BOOST_AUTO_TEST_CASE(InactiveServerIsDisabledExceptOnMinLevel)
{
	ServerPool pool;
	AddTestServer(&pool, 1, true, 0, false, 0, 1);
	AddTestServer(&pool, 2, false, 0, false, 0, 1);
	AddTestServer(&pool, 3, true, 1, false, 0, 1);
	AddTestServer(&pool, 4, false, 1, false, 0, 1);
	pool.NormalizeLevels();

	BOOST_CHECK_EQUAL(pool.GetServers()->at(0)->GetNormLevel(), 0);
	BOOST_CHECK_EQUAL(pool.GetServers()->at(1)->GetNormLevel(), 0);
	BOOST_CHECK_EQUAL(pool.GetServers()->at(2)->GetNormLevel(), 1);
	BOOST_CHECK_EQUAL(pool.GetServers()->at(3)->GetNormLevel(), -1);
}

// A server switched on at runtime needs its place in the submit queue, which is sized once at start.
BOOST_AUTO_TEST_CASE(ConfiguredConnectionsIncludeInactiveServers)
{
	ServerPool pool;
	AddTestServer(&pool, 1, false, 0, false, 0, 4);
	AddTestServer(&pool, 2, true, 0, false, 0, 3);

	BOOST_CHECK_EQUAL(pool.ConfiguredConnections(), 7U);
}

BOOST_AUTO_TEST_CASE(NntpServersCarryTheIpVersionOfEachServer)
{
	ServerPool pool;
	// Constructor order: id, active, name, host, port, ipVersion (0 auto, 4 IPv4, 6 IPv6), ...
	for (int ipVersion : {0, 4, 6})
	{
		pool.AddServer(std::make_unique<NewsServer>(ipVersion + 1, true, nullptr, "", 119, ipVersion, 0, "", "", false,
													false, nullptr, 1, 0, 0, 0, false, Options::cvStrict));
	}

	const auto servers = pool.NntpServers(std::chrono::seconds(60));

	BOOST_REQUIRE_EQUAL(servers.size(), 3U);
	BOOST_CHECK(servers[0].connect.ipVersion == network::IPVersion::Auto);
	BOOST_CHECK(servers[1].connect.ipVersion == network::IPVersion::V4);
	BOOST_CHECK(servers[2].connect.ipVersion == network::IPVersion::V6);
}

BOOST_AUTO_TEST_CASE(NntpServersCarryTheOptionsOfEachServer)
{
	ServerPool pool;
	// Constructor order: id, active, name, host, port, ipVersion, pipelineMode, user, pass, joinGroup, tls, cipher,
	// connections, retention, level, group, optional, certVerification
	pool.AddServer(std::make_unique<NewsServer>(3, true, "main", "news.example", 563, 0, 0, "user", "secret", true,
												true, "AES256-SHA", 7, 90, 0, 4, true, Options::cvMinimal));

	const auto servers = pool.NntpServers(std::chrono::seconds(45));

	BOOST_REQUIRE_EQUAL(servers.size(), 1U);
	const auto& server = servers.front();
	BOOST_CHECK_EQUAL(server.view.id, 3);
	BOOST_CHECK_EQUAL(server.view.group, 4);
	BOOST_CHECK(server.view.optional);
	BOOST_CHECK_EQUAL(server.view.retention, 90);
	BOOST_CHECK_EQUAL(server.maxConnections, 7);
	BOOST_CHECK_EQUAL(server.connect.name, "main");
	BOOST_CHECK_EQUAL(server.connect.host, "news.example");
	BOOST_CHECK_EQUAL(server.connect.port, 563);
	BOOST_CHECK_EQUAL(server.connect.username, "user");
	BOOST_CHECK_EQUAL(server.connect.password, "secret");
	BOOST_CHECK(server.connect.joinGroup);
	BOOST_CHECK(server.connect.tls);
	BOOST_CHECK_EQUAL(server.connect.cipher, "AES256-SHA");
	BOOST_CHECK(server.connect.timeout == std::chrono::seconds(45));
	BOOST_CHECK(server.connect.verification == network::CertVerification::Minimal);
}

BOOST_AUTO_TEST_CASE(ActiveConnectionsSumsOnlyActiveServers)
{
	ServerPool pool;
	BOOST_CHECK_EQUAL(pool.ActiveConnections(), 0U);

	AddTestServer(&pool, 1, true, 0, false, 0, 10);
	AddTestServer(&pool, 2, false, 0, false, 0, 50);
	AddTestServer(&pool, 3, true, 1, false, 0, 20);

	BOOST_CHECK_EQUAL(pool.ActiveConnections(), 30U);

	AddTestServer(&pool, 4, true, 1, false, 0, -5);
	BOOST_CHECK_EQUAL(pool.ActiveConnections(), 30U);
}

BOOST_AUTO_TEST_CASE(ServerQuotaReachedIsSentAsBlockedWithoutConnections)
{
	ServerPool pool;
	AddTestServer(&pool, 1, true, 0, false, 0, 2);
	AddTestServer(&pool, 2, true, 1, false, 0, 1);

	NewsServer* serv1 = pool.GetServers()->at(0).get();
	serv1->SetQuota(500);
	serv1->SetQuotaReached(true);
	pool.NormalizeLevels();

	const auto servers = pool.NntpServers(std::chrono::seconds(60));
	BOOST_REQUIRE_EQUAL(servers.size(), 2U);
	BOOST_CHECK_EQUAL(servers[0].maxConnections, 0);
	BOOST_CHECK(servers[0].view.quotaBlocked);
	// The minimum level keeps its quota-blocked server so that backups never act as main servers.
	BOOST_CHECK_EQUAL(servers[0].view.level, 0);
	BOOST_CHECK_EQUAL(servers[1].maxConnections, 1);
	BOOST_CHECK(!servers[1].view.quotaBlocked);

	serv1->SetQuotaReached(false);
	pool.NormalizeLevels();
	const auto restored = pool.NntpServers(std::chrono::seconds(60));
	BOOST_CHECK_EQUAL(restored[0].maxConnections, 2);
	BOOST_CHECK(!restored[0].view.quotaBlocked);
}

BOOST_AUTO_TEST_CASE(ServerQuotaReachedServerBelowMinLevelLeavesTheWalk)
{
	ServerPool pool;
	AddTestServer(&pool, 1, true, 0, false, 0, 2);
	AddTestServer(&pool, 2, true, 1, false, 0, 2);
	AddTestServer(&pool, 3, true, 2, false, 0, 2);

	pool.GetServers()->at(1)->SetQuotaReached(true);
	pool.NormalizeLevels();

	BOOST_CHECK_EQUAL(pool.GetServers()->at(0)->GetNormLevel(), 0);
	BOOST_CHECK_EQUAL(pool.GetServers()->at(1)->GetNormLevel(), -1);
	BOOST_CHECK_EQUAL(pool.GetServers()->at(2)->GetNormLevel(), 1);
}

BOOST_AUTO_TEST_CASE(ServerQuotaPartialLevelKeepsSiblingServerActive)
{
	ServerPool pool;
	AddTestServer(&pool, 1, true, 0, false, 0, 2);
	AddTestServer(&pool, 2, true, 0, false, 0, 2);
	pool.GetServers()->at(0)->SetQuotaReached(true);
	pool.NormalizeLevels();

	const auto servers = pool.NntpServers(std::chrono::seconds(60));
	BOOST_REQUIRE_EQUAL(servers.size(), 2U);
	BOOST_CHECK_EQUAL(servers[0].maxConnections, 0);
	BOOST_CHECK(servers[0].view.quotaBlocked);
	BOOST_CHECK_EQUAL(servers[1].maxConnections, 2);
	BOOST_CHECK(!servers[1].view.quotaBlocked);
}

BOOST_AUTO_TEST_CASE(DisabledMinLevelServerWithStaleQuotaFlagIsNotQuotaBlocked)
{
	ServerPool pool;
	AddTestServer(&pool, 1, false, 0, false, 0, 2);
	AddTestServer(&pool, 2, true, 1, false, 0, 2);
	pool.GetServers()->at(0)->SetQuotaReached(true);
	pool.NormalizeLevels();

	const auto servers = pool.NntpServers(std::chrono::seconds(60));
	BOOST_REQUIRE_EQUAL(servers.size(), 2U);
	BOOST_CHECK(!servers[0].view.quotaBlocked);
	BOOST_CHECK_EQUAL(servers[0].view.level, 0);
	BOOST_CHECK_EQUAL(servers[1].view.level, 1);
}

BOOST_AUTO_TEST_CASE(ServerQuotaAllExhaustedSendsNoConnections)
{
	ServerPool pool;
	AddTestServer(&pool, 1, true, 0, false, 0, 2);
	AddTestServer(&pool, 2, true, 1, false, 0, 2);
	pool.GetServers()->at(0)->SetQuotaReached(true);
	pool.GetServers()->at(1)->SetQuotaReached(true);
	pool.NormalizeLevels();

	for (const auto& server : pool.NntpServers(std::chrono::seconds(60)))
	{
		BOOST_CHECK_EQUAL(server.maxConnections, 0);
		BOOST_CHECK(server.view.quotaBlocked);
	}
}

BOOST_AUTO_TEST_SUITE_END()
