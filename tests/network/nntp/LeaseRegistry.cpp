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
#include <stdexcept>
#include <vector>

#include "LeaseRegistry.h"

BOOST_AUTO_TEST_SUITE(NetworkTest)

using network::nntp::LeaseKind;
using network::nntp::LeaseRegistry;
using network::nntp::Running;

namespace
{

// Returns before the end of the frame: the guard must still erase the key.
bool LeaveEarly(std::mutex& mutex, LeaseRegistry& registry, LeaseRegistry::Key key)
{
	LeaseRegistry::Scoped scoped{mutex, registry, key};
	return false;
}

} // namespace

BOOST_AUTO_TEST_CASE(LeaseRegistry_ScopedKeepsKeyUntilFrameEnds)
{
	std::mutex mutex;
	LeaseRegistry registry;
	boost::asio::cancellation_signal signal;
	registry.Add(&signal, Running{});
	{
		LeaseRegistry::Scoped scoped{mutex, registry, &signal};
		BOOST_CHECK(!registry.Empty());
	}
	BOOST_CHECK(registry.Empty());
}

BOOST_AUTO_TEST_CASE(LeaseRegistry_ScopedErasesKeyOnEarlyReturn)
{
	std::mutex mutex;
	LeaseRegistry registry;
	boost::asio::cancellation_signal signal;
	registry.Add(&signal, Running{});
	BOOST_CHECK(!LeaveEarly(mutex, registry, &signal));
	BOOST_CHECK(registry.Empty());
}

BOOST_AUTO_TEST_CASE(LeaseRegistry_TargetsForFilesMatchesListedFiles)
{
	boost::asio::io_context ctx;
	LeaseRegistry registry;
	auto first = std::make_shared<boost::asio::cancellation_signal>();
	auto second = std::make_shared<boost::asio::cancellation_signal>();
	Running firstRunning{first, ctx.get_executor(), LeaseKind::Article, {7, 8}};
	firstRunning.serverId = 3;
	registry.Add(first.get(), std::move(firstRunning));
	registry.Add(second.get(), Running{second, ctx.get_executor(), LeaseKind::Article, {9}});

	const int64_t listed[] = {7};
	const auto targets = registry.TargetsForFiles(listed);
	BOOST_REQUIRE_EQUAL(targets.size(), 1U);
	BOOST_CHECK(targets[0].signal == first);
	BOOST_CHECK_EQUAL(targets[0].serverId, 3);

	const int64_t unlisted[] = {10};
	BOOST_CHECK(registry.TargetsForFiles(unlisted).empty());

	const int serverIds[] = {3};
	const auto byServer = registry.TargetsForServers(serverIds);
	BOOST_REQUIRE_EQUAL(byServer.size(), 1U);
	BOOST_CHECK(byServer[0].signal == first);
	const int otherServers[] = {4};
	BOOST_CHECK(registry.TargetsForServers(otherServers).empty());
}

// One throwing cancellation handler must not escape Deliver or keep the next target from being cancelled.
BOOST_AUTO_TEST_CASE(LeaseRegistry_DeliverCancelsAllTargetsDespiteHandlerThrow)
{
	boost::asio::io_context ctx;
	auto throwing = std::make_shared<boost::asio::cancellation_signal>();
	auto normal = std::make_shared<boost::asio::cancellation_signal>();
	int emitted = 0;
	throwing->slot().assign(
		[&emitted](boost::asio::cancellation_type_t)
		{
			++emitted;
			throw std::runtime_error("boom");
		});
	normal->slot().assign([&emitted](boost::asio::cancellation_type_t) { ++emitted; });
	const std::vector<LeaseRegistry::CancelTarget> targets{{throwing, ctx.get_executor()},
														   {normal, ctx.get_executor()}};

	BOOST_CHECK_NO_THROW(LeaseRegistry::Deliver(targets));
	BOOST_CHECK_NO_THROW(ctx.run());
	BOOST_CHECK_EQUAL(emitted, 2);
}

BOOST_AUTO_TEST_CASE(LeaseRegistry_CancelAllIsNoexceptWithThrowingHandler)
{
	boost::asio::io_context ctx;
	LeaseRegistry registry;
	auto signal = std::make_shared<boost::asio::cancellation_signal>();
	signal->slot().assign([](boost::asio::cancellation_type_t) { throw std::runtime_error("boom"); });
	registry.Add(signal.get(), Running{signal, ctx.get_executor(), LeaseKind::Check, {}});

	BOOST_CHECK_NO_THROW(registry.CancelAll());
	BOOST_CHECK_NO_THROW(ctx.run());
}

BOOST_AUTO_TEST_SUITE_END()
