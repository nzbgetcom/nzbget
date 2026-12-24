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
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "NewsServer.h"
#include "Options.h"
#include "PerformanceValidator.h"
#include "ThreadPlan.h"

BOOST_AUTO_TEST_SUITE(SystemHealthTest)

using namespace SystemHealth::Performance;

namespace
{

constexpr int AUTO_IP_VERSION = 0;
constexpr int AUTO_PIPELINE_MODE = 0;

std::unique_ptr<NewsServer> MakeServer(bool active, int connections)
{
	return std::make_unique<NewsServer>(1, active, "Server", "news.example.com", 563, AUTO_IP_VERSION,
										AUTO_PIPELINE_MODE, "", "",
										false, true, "", connections, 0, 0, 0, false, Options::cvStrict);
}

} // namespace

BOOST_AUTO_TEST_CASE(NetworkThreadsValidator_AutomaticIsInfo)
{
	Options::CmdOptList cmdOpts;
	cmdOpts.push_back("NetworkThreads=0");
	Options options(&cmdOpts, nullptr);
	const Servers servers;

	BOOST_CHECK(NetworkThreadsValidator(options, servers).Validate().IsInfo());
}

BOOST_AUTO_TEST_CASE(DiskThreadsValidator_AutomaticIsInfo)
{
	Options::CmdOptList cmdOpts;
	cmdOpts.push_back("DiskThreads=0");
	Options options(&cmdOpts, nullptr);
	const Servers servers;

	BOOST_CHECK(DiskThreadsValidator(options, servers).Validate().IsInfo());
}

BOOST_AUTO_TEST_CASE(NetworkThreadsValidator_WarnsAboveTwiceTheCores)
{
	const size_t cores = std::thread::hardware_concurrency();
	BOOST_REQUIRE(cores > 0);
	if (2 * cores >= async::MAX_POOL_THREADS)
	{
		BOOST_TEST_MESSAGE("cores exceed the pool limit: the warning cannot be reached below it");
		return;
	}
	const std::string option = "NetworkThreads=" + std::to_string(2 * cores + 1);
	Options::CmdOptList cmdOpts{option.c_str()};
	Options options(&cmdOpts, nullptr);
	const Servers servers;

	BOOST_CHECK(NetworkThreadsValidator(options, servers).Validate().IsWarning());
}

BOOST_AUTO_TEST_CASE(DiskThreadsValidator_WarnsAboveTwiceTheCores)
{
	const size_t cores = std::thread::hardware_concurrency();
	BOOST_REQUIRE(cores > 0);
	if (2 * cores >= async::MAX_POOL_THREADS)
	{
		BOOST_TEST_MESSAGE("cores exceed the pool limit: the warning cannot be reached below it");
		return;
	}
	const std::string option = "DiskThreads=" + std::to_string(2 * cores + 1);
	Options::CmdOptList cmdOpts{option.c_str()};
	Options options(&cmdOpts, nullptr);
	const Servers servers;

	BOOST_CHECK(DiskThreadsValidator(options, servers).Validate().IsWarning());
}

BOOST_AUTO_TEST_CASE(NetworkThreadsValidator_WarnsAboveServerConnections)
{
	Options::CmdOptList cmdOpts;
	cmdOpts.push_back("NetworkThreads=3");
	Options options(&cmdOpts, nullptr);
	Servers servers;
	servers.push_back(MakeServer(true, 2));

	BOOST_CHECK(NetworkThreadsValidator(options, servers).Validate().IsWarning());
}

BOOST_AUTO_TEST_CASE(DiskThreadsValidator_WarnsAboveServerConnections)
{
	Options::CmdOptList cmdOpts;
	cmdOpts.push_back("DiskThreads=3");
	Options options(&cmdOpts, nullptr);
	Servers servers;
	servers.push_back(MakeServer(true, 2));

	BOOST_CHECK(DiskThreadsValidator(options, servers).Validate().IsWarning());
}

BOOST_AUTO_TEST_CASE(NetworkThreadsValidator_ConfiguredWithinConnectionsIsInfo)
{
	Options::CmdOptList cmdOpts;
	cmdOpts.push_back("NetworkThreads=2");
	Options options(&cmdOpts, nullptr);
	Servers servers;
	servers.push_back(MakeServer(true, 8));

	BOOST_CHECK(NetworkThreadsValidator(options, servers).Validate().IsInfo());
}

// The network pool keeps two threads for HTTP, so two threads over one connection are not idle.
BOOST_AUTO_TEST_CASE(NetworkThreadsValidator_TwoThreadsOverOneConnectionIsInfo)
{
	Options::CmdOptList cmdOpts;
	cmdOpts.push_back("NetworkThreads=2");
	Options options(&cmdOpts, nullptr);
	Servers servers;
	servers.push_back(MakeServer(true, 1));

	BOOST_CHECK(NetworkThreadsValidator(options, servers).Validate().IsInfo());
}

// Only active servers open connections: the inactive one would make 3 threads look fine.
BOOST_AUTO_TEST_CASE(NetworkThreadsValidator_IgnoresInactiveServers)
{
	Options::CmdOptList cmdOpts;
	cmdOpts.push_back("NetworkThreads=3");
	Options options(&cmdOpts, nullptr);
	Servers servers;
	servers.push_back(MakeServer(true, 1));
	servers.push_back(MakeServer(false, 8));

	BOOST_CHECK(NetworkThreadsValidator(options, servers).Validate().IsWarning());
}

// The automatic size must follow the configured other pool, so the message is compared with MakeThreadPlan.
BOOST_AUTO_TEST_CASE(NetworkThreadsValidator_AutomaticMessageUsesConfiguredDisk)
{
	Options::CmdOptList cmdOpts;
	cmdOpts.push_back("DiskThreads=3");
	Options options(&cmdOpts, nullptr);
	Servers servers;
	servers.push_back(MakeServer(true, 50));

	const size_t cores = std::thread::hardware_concurrency();
	const std::string expected = "'NetworkThreads' is automatic: " +
								 std::to_string(async::MakeThreadPlan(cores, 50, 0, 3).network) +
								 " thread(s) on this machine";
	BOOST_CHECK_EQUAL(NetworkThreadsValidator(options, servers).Validate().GetMessage(), expected);
}

BOOST_AUTO_TEST_CASE(DiskThreadsValidator_AutomaticMessageUsesConfiguredNetwork)
{
	Options::CmdOptList cmdOpts;
	cmdOpts.push_back("NetworkThreads=5");
	Options options(&cmdOpts, nullptr);
	Servers servers;
	servers.push_back(MakeServer(true, 50));

	const size_t cores = std::thread::hardware_concurrency();
	const std::string expected = "'DiskThreads' is automatic: " +
								 std::to_string(async::MakeThreadPlan(cores, 50, 5, 0).disk) +
								 " thread(s) on this machine";
	BOOST_CHECK_EQUAL(DiskThreadsValidator(options, servers).Validate().GetMessage(), expected);
}

// Equal counts are not more than the connections: the boundary is strict.
BOOST_AUTO_TEST_CASE(NetworkThreadsValidator_ThreadsEqualToConnectionsIsInfo)
{
	Options::CmdOptList cmdOpts;
	cmdOpts.push_back("NetworkThreads=2");
	Options options(&cmdOpts, nullptr);
	Servers servers;
	servers.push_back(MakeServer(true, 2));

	BOOST_CHECK(NetworkThreadsValidator(options, servers).Validate().IsInfo());
}

// Above both limits the connection message wins, because it is the one the user can act on.
BOOST_AUTO_TEST_CASE(NetworkThreadsValidator_ConnectionMessageTakesPriorityOverCores)
{
	const size_t cores = std::thread::hardware_concurrency();
	BOOST_REQUIRE(cores > 0);
	const std::string option = "NetworkThreads=" + std::to_string(2 * cores + 1);
	Options::CmdOptList cmdOpts{option.c_str()};
	Options options(&cmdOpts, nullptr);
	Servers servers;
	servers.push_back(MakeServer(true, 1));

	const std::string message = NetworkThreadsValidator(options, servers).Validate().GetMessage();
	BOOST_CHECK(message.find("server connections") != std::string::npos);
	BOOST_CHECK(message.find("CPU cores") == std::string::npos);
}

BOOST_AUTO_TEST_CASE(CountActiveConnections_CountsOnlyActiveServers)
{
	Servers servers;
	servers.push_back(MakeServer(true, 2));
	servers.push_back(MakeServer(true, 3));
	servers.push_back(MakeServer(false, 8));
	servers.push_back(MakeServer(true, 0));

	BOOST_CHECK_EQUAL(CountActiveConnections(servers), 5U);
}

BOOST_AUTO_TEST_SUITE_END()
