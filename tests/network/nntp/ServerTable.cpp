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

#include "ServerTable.h"

using namespace network::nntp;

BOOST_AUTO_TEST_SUITE(NetworkTest)

namespace
{

ServerTable::Configs OneServer(PipelineMode mode, bool quotaBlocked = false)
{
	ServerConfig config;
	config.view.id = 1;
	config.view.quotaBlocked = quotaBlocked;
	config.maxConnections = 4;
	config.pipelining = mode;
	return {{1, config}};
}

} // namespace

BOOST_AUTO_TEST_CASE(ServerTable_SecondRefusalPinsAndBlocksOnlyPipelined)
{
	for (const PipelineMode mode : {PipelineMode::Auto, PipelineMode::Pipelined})
	{
		ServerTable servers;
		servers.Replace(OneServer(mode));
		BOOST_CHECK(!servers.RefusePipelining(1));
		BOOST_CHECK(!servers.OneRequestAtATime(1));

		BOOST_CHECK(servers.RefusePipelining(1) == mode);
		BOOST_CHECK(servers.OneRequestAtATime(1));
		BOOST_CHECK_EQUAL(servers.Blocked(1), mode == PipelineMode::Pipelined);

		servers.Replace(OneServer(mode));
		BOOST_CHECK(!servers.OneRequestAtATime(1));
	}
}

BOOST_AUTO_TEST_CASE(ServerTable_LimitsUseConfiguredConnectionCount)
{
	ServerTable servers;
	ServerTable::Configs configs = OneServer(PipelineMode::Auto);
	configs[1].maxConnections = 16;
	servers.Replace(configs);
	BOOST_CHECK_EQUAL(servers.Limits(1).min, 4u);
	BOOST_CHECK_EQUAL(servers.Limits(1).max, MAX_PIPELINE_DEPTH);

	configs[1].maxConnections = 64;
	servers.Replace(configs);
	BOOST_CHECK_EQUAL(servers.Limits(1).min, 2u);

	configs[1].pipelining = PipelineMode::Sequential;
	servers.Replace(configs);
	BOOST_CHECK_EQUAL(servers.Limits(1).min, 1u);
	BOOST_CHECK_EQUAL(servers.Limits(1).max, 1u);
}

BOOST_AUTO_TEST_CASE(ServerTable_SequentialTakesOneRequestAtATime)
{
	ServerTable servers;
	servers.Replace(OneServer(PipelineMode::Sequential));

	BOOST_CHECK(servers.OneRequestAtATime(1));
	BOOST_CHECK(!servers.Blocked(1));
}

BOOST_AUTO_TEST_CASE(ServerTable_ReportsServersChangedByNewSettings)
{
	ServerTable servers;
	servers.Replace(OneServer(PipelineMode::Auto));
	std::vector<int> quotaBlocked;

	BOOST_CHECK(servers.ChangedBy(OneServer(PipelineMode::Auto), quotaBlocked).empty());
	BOOST_CHECK(servers.ChangedBy(OneServer(PipelineMode::Sequential), quotaBlocked) == std::vector<int>({1}));
	BOOST_CHECK(quotaBlocked.empty());
	BOOST_CHECK(servers.ChangedBy(OneServer(PipelineMode::Auto, true), quotaBlocked) == std::vector<int>({1}));
	BOOST_CHECK(quotaBlocked == std::vector<int>({1}));
}

// A lone 500 on BODY pins the server to ARTICLE only with a second one close behind it.
BOOST_AUTO_TEST_CASE(ServerTable_SecondBodyRejectionPinsServerToArticle)
{
	ServerTable servers;
	servers.Replace(OneServer(PipelineMode::Auto));
	BOOST_CHECK(!servers.RejectBody(1));
	BOOST_CHECK(!servers.BodyUnsupported(1));
	BOOST_CHECK(servers.RejectBody(1));
	BOOST_CHECK(servers.BodyUnsupported(1));

	servers.Replace(OneServer(PipelineMode::Auto));
	BOOST_CHECK(!servers.BodyUnsupported(1));
}

BOOST_AUTO_TEST_SUITE_END()
