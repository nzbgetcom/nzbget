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

#include <boost/asio/io_context.hpp>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "../TestSupport.h"
#include "daemon/network/Transport.h"
#include "daemon/network/nntp/ArticleClaimer.h"

BOOST_AUTO_TEST_SUITE(NetworkTest)

using namespace network;
using namespace network::nntp;
using namespace std::chrono_literals;

namespace
{

constexpr int64_t NOW = 1000;
constexpr int64_t RETRY_INTERVAL = 60;

ServerView Server(int id, int level, int retention = 0)
{
	ServerView server;
	server.id = id;
	server.level = level;
	server.active = true;
	server.retention = retention;
	server.freeConnections = 1;
	server.connections = 1;
	return server;
}

void QueueJob(ArticleQueue& queue, NntpDispatcher& dispatcher, int64_t fileId, int64_t fileTime = NOW,
			  std::vector<std::string> groups = {"alt.binaries.test"}, bool force = false, int failedServer = 0,
			  int desiredServerId = 0)
{
	ArticleJob job;
	job.fileId = fileId;
	job.messageId = "a" + std::to_string(fileId) + "@x";
	job.groups = std::move(groups);
	job.fileTime = fileTime;
	job.force = force;
	job.desiredServerId = desiredServerId;
	ArticleTask task = dispatcher.Begin(job.fileTime, job.desiredServerId, job.force, job.extraPriority);
	task.fileId = fileId;
	if (failedServer != 0)
	{
		task.failedServers.push_back(failedServer);
	}
	queue.PushBack(Pending{std::move(job), std::move(task), static_cast<uint64_t>(fileId)});
}

class ScriptTransport final : public Transport
{
public:
	explicit ScriptTransport(std::string input) : m_input(std::move(input)) {}

	Awaitable<Result<size_t>> Read(MutableBuffer buffer) override
	{
		if (m_position == m_input.size())
		{
			co_return Error::ConnectionLost;
		}
		const size_t count = std::min(buffer.size(), m_input.size() - m_position);
		std::memcpy(buffer.data(), m_input.data() + m_position, count);
		m_position += count;
		co_return count;
	}

	Awaitable<Result<void>> Send(ConstBuffer) override
	{
		co_return Result<void>{};
	}

	void SetReadCap(std::optional<std::chrono::steady_clock::time_point>) override {}
	Awaitable<Result<void>> Close() override { co_return Result<void>{}; }
	tcp::endpoint LocalEndpoint() override { return tcp::endpoint{}; }
	void Cancel() noexcept override {}

private:
	std::string m_input;
	size_t m_position{0};
};

class ScriptConnector final : public Connector
{
public:
	explicit ScriptConnector(std::shared_ptr<Transport> transport) : m_transport(std::move(transport)) {}

	Awaitable<Result<std::shared_ptr<Transport>>> Connect() override { co_return m_transport; }

private:
	std::shared_ptr<Transport> m_transport;
};

LeaseState MakeLease(asio::io_context& ctx, int serverId)
{
	LeaseState lease;
	lease.serverId = serverId;
	lease.connect.joinGroup = true;
	lease.slot.executor = ctx.get_executor();
	lease.slot.connection = std::make_unique<ConnectionSlot>(size_t{1});
	return lease;
}

void SelectGroup(asio::io_context& ctx, LeaseState& lease, const std::string& group)
{
	auto transport = std::make_shared<ScriptTransport>("200 ready\r\n211 1 1 1 " + group + "\r\n");
	ScriptConnector connector(transport);
	SessionOutcome opened;
	RunBlocking(ctx,
				[&]() -> Awaitable<void>
				{
					opened = co_await lease.slot.connection->Open(connector, "", "", 5s, {});
				}());
	BOOST_REQUIRE(opened.Ok());

	ConnectionSlot::GroupJoin joined;
	RunBlocking(ctx,
				[&]() -> Awaitable<void>
				{
					joined = co_await lease.slot.connection->EnsureGroup(group);
				}());
	BOOST_REQUIRE(joined.error == Error::None);
}

} // namespace

// Only articles this lease could actually take count toward its tail, and counting stops at the limit.
BOOST_AUTO_TEST_CASE(ArticleClaimer_CountForCountsEligibleArticlesUpToLimit)
{
	asio::io_context ctx;
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	dispatcher.SetServers({Server(1, 0, 10), Server(2, 0), Server(3, 1)});
	ArticleQueue queue;
	LeaseRegistry registry;
	SessionStartSpacing spacing{0ms};
	ArticleClaimer claimer(queue, registry, dispatcher, spacing);
	QueueJob(queue, dispatcher, 1);
	QueueJob(queue, dispatcher, 2);
	QueueJob(queue, dispatcher, 3, NOW, {"alt.binaries.test"}, false, 1);
	QueueJob(queue, dispatcher, 4, NOW - 11 * 86400);
	QueueJob(queue, dispatcher, 5, NOW, {"alt.binaries.test"}, false, 0, 2);
	QueueJob(queue, dispatcher, 6);
	QueueJob(queue, dispatcher, 7, NOW, {"alt.binaries.test"}, true);
	LeaseState lease = MakeLease(ctx, 1);

	BOOST_CHECK_EQUAL(claimer.CountFor(lease, nullptr, NOW, 10), 4U);
	BOOST_CHECK_EQUAL(claimer.CountFor(lease, nullptr, NOW, 2), 2U);

	dispatcher.SetAdmission(Admission{true, false, {}});
	BOOST_CHECK_EQUAL(claimer.CountFor(lease, nullptr, NOW, 10), 1U);

	dispatcher.SetAdmission(Admission{false, false, {1}});
	BOOST_CHECK_EQUAL(claimer.CountFor(lease, nullptr, NOW, 10), 3U);
}

BOOST_AUTO_TEST_CASE(ArticleClaimer_CountForSkipsArticlesBeyondRetention)
{
	asio::io_context ctx;
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	dispatcher.SetServers({Server(1, 0, 10)});
	ArticleQueue queue;
	LeaseRegistry registry;
	SessionStartSpacing spacing{0ms};
	ArticleClaimer claimer(queue, registry, dispatcher, spacing);
	const int64_t now = 11 * 86400;
	QueueJob(queue, dispatcher, 1, now - 10 * 86400);
	QueueJob(queue, dispatcher, 2, now - 11 * 86400);
	LeaseState lease = MakeLease(ctx, 1);

	BOOST_CHECK_EQUAL(claimer.CountFor(lease, nullptr, now, 10), 1U);
}

// After the first article a JoinGroup lease serves only its selected group, and the count follows the same rule
// as the actual claim.
BOOST_AUTO_TEST_CASE(ArticleClaimer_CountForFiltersBySelectedGroupAfterFirstArticle)
{
	asio::io_context ctx;
	NntpDispatcher dispatcher(RETRY_INTERVAL, 1);
	dispatcher.SetServers({Server(1, 0)});
	ArticleQueue queue;
	LeaseRegistry registry;
	SessionStartSpacing spacing{0ms};
	ArticleClaimer claimer(queue, registry, dispatcher, spacing);
	QueueJob(queue, dispatcher, 1, NOW, {"alt.binaries.one"});
	QueueJob(queue, dispatcher, 2, NOW, {"alt.binaries.two"});
	QueueJob(queue, dispatcher, 3, NOW, {"alt.binaries.two", "alt.binaries.one"});
	LeaseState lease = MakeLease(ctx, 1);
	SelectGroup(ctx, lease, "alt.binaries.one");
	Running started{std::make_shared<asio::cancellation_signal>(), ctx.get_executor(), LeaseKind::Article, {}, false};
	started.serverId = 1;

	BOOST_CHECK_EQUAL(claimer.CountFor(lease, nullptr, NOW, 10), 3U);
	BOOST_CHECK_EQUAL(claimer.CountFor(lease, &started, NOW, 10), 2U);
	auto found = claimer.FindFor(lease, &started, NOW);
	BOOST_REQUIRE(found != queue.end());
	BOOST_CHECK_EQUAL(found->job.fileId, 1);
}

BOOST_AUTO_TEST_SUITE_END()
