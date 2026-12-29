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
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "../TestSupport.h"
#include "daemon/network/Transport.h"
#include "daemon/network/nntp/ArticleAttempt.h"
#include "daemon/network/nntp/ArticleSink.h"
#include "daemon/network/nntp/AttemptHost.h"
#include "daemon/network/nntp/ConnectionSlot.h"
#include "daemon/network/nntp/LeaseState.h"
#include "daemon/network/nntp/PipelineWindow.h"
#include "daemon/network/nntp/RateLimiter.h"
#include "daemon/network/nntp/ServerOutageLog.h"
#include "daemon/network/nntp/SessionOpener.h"
#include "YencFixtures.h"

BOOST_AUTO_TEST_SUITE(NetworkTest)

using namespace network;
using namespace network::nntp;
using namespace std::chrono_literals;

static_assert(std::is_abstract_v<AttemptHost>, "AttemptHost must be a pure port");
static_assert(std::has_virtual_destructor_v<AttemptHost>, "AttemptHost needs a virtual destructor");

namespace
{

class NullSink final : public ArticleSink
{
public:
	Awaitable<Result<void>> Begin(const ArticleMeta&, int64_t) override { co_return Result<void>{}; }
	Awaitable<Result<void>> Write(std::span<const char>) override { co_return Result<void>{}; }
	Awaitable<Result<void>> End(const ArticleMeta&) override { co_return Result<void>{}; }
	Awaitable<void> Close(bool) override { co_return; }
};

// Records discarding closes and can fail either Begin or Close to exercise the attempt's exception boundaries.
class ControlledSink final : public ArticleSink
{
public:
	ControlledSink(std::shared_ptr<std::vector<bool>> closes, bool throwOnBegin, bool throwOnClose)
		: m_closes(std::move(closes)), m_throwOnBegin(throwOnBegin), m_throwOnClose(throwOnClose)
	{
	}
	Awaitable<Result<void>> Begin(const ArticleMeta&, int64_t) override
	{
		if (m_throwOnBegin)
		{
			throw std::runtime_error("begin failed");
		}
		co_return Result<void>{};
	}
	Awaitable<Result<void>> Write(std::span<const char>) override { co_return Result<void>{}; }
	Awaitable<Result<void>> End(const ArticleMeta&) override { co_return Result<void>{}; }
	Awaitable<void> Close(bool success) override
	{
		m_closes->push_back(success);
		if (m_throwOnClose)
		{
			throw std::runtime_error("close failed");
		}
		co_return;
	}

private:
	std::shared_ptr<std::vector<bool>> m_closes;
	bool m_throwOnBegin;
	bool m_throwOnClose;
};

/// Replays fixed reply bytes and returns eofError once they are consumed.
class ScriptTransport final : public Transport
{
public:
	explicit ScriptTransport(std::string input, Error eofError = Error::ConnectionLost)
		: m_input(std::move(input)), m_eofError(eofError)
	{
	}

	Awaitable<Result<size_t>> Read(MutableBuffer buffer) override
	{
		if (m_position == m_input.size())
		{
			co_return m_eofError;
		}
		const size_t count = std::min(buffer.size(), m_input.size() - m_position);
		std::memcpy(buffer.data(), m_input.data() + m_position, count);
		m_position += count;
		co_return count;
	}

	Awaitable<Result<void>> Send(ConstBuffer buffer) override
	{
		m_sent.append(static_cast<const char*>(buffer.data()), buffer.size());
		co_return Result<void>{};
	}

	void SetReadCap(std::optional<std::chrono::steady_clock::time_point>) override {}
	Awaitable<Result<void>> Close() override { co_return Result<void>{}; }
	tcp::endpoint LocalEndpoint() override { return tcp::endpoint{}; }
	void Cancel() noexcept override {}

	const std::string& Sent() const noexcept { return m_sent; }

private:
	std::string m_input;
	Error m_eofError;
	size_t m_position{0};
	std::string m_sent;
};

class ScriptConnector final : public Connector
{
public:
	ScriptConnector(std::shared_ptr<Transport> transport, std::optional<Error> connectError = std::nullopt)
		: m_transport(std::move(transport)), m_connectError(connectError)
	{
	}

	Awaitable<Result<std::shared_ptr<Transport>>> Connect() override
	{
		if (m_connectError)
		{
			co_return *m_connectError;
		}
		co_return m_transport;
	}

private:
	std::shared_ptr<Transport> m_transport;
	std::optional<Error> m_connectError;
};

struct ScriptEntry
{
	std::string input;
	Error eofError{Error::ConnectionLost};
	std::optional<Error> makeError;
	std::optional<Error> connectError;
};

class ScriptFactory final : public ConnectorFactory
{
public:
	void AddScript(std::string input, Error eofError = Error::ConnectionLost)
	{
		ScriptEntry entry;
		entry.input = std::move(input);
		entry.eofError = eofError;
		m_entries.push_back(std::move(entry));
	}

	void AddMakeError(Error error)
	{
		ScriptEntry entry;
		entry.makeError = error;
		m_entries.push_back(std::move(entry));
	}

	void AddConnectError(Error error)
	{
		ScriptEntry entry;
		entry.connectError = error;
		m_entries.push_back(std::move(entry));
	}

	Result<std::unique_ptr<Connector>> Make(const ServerCheck&, Executor) override
	{
		if (m_entries.empty())
		{
			return Error::InvalidState;
		}
		ScriptEntry entry = std::move(m_entries.front());
		m_entries.pop_front();
		if (entry.makeError)
		{
			return *entry.makeError;
		}
		auto transport = std::make_shared<ScriptTransport>(std::move(entry.input), entry.eofError);
		transports.push_back(transport);
		return std::unique_ptr<Connector>(
			std::make_unique<ScriptConnector>(std::move(transport), entry.connectError));
	}

	std::vector<std::shared_ptr<ScriptTransport>> transports;

private:
	std::deque<ScriptEntry> m_entries;
};

class RecordingHost final : public AttemptHost
{
public:
	std::vector<std::string> jobGroups{"alt.binaries.test"};

	bool Claim(LeaseState& lease) override
	{
		if (claimsRemaining == 0)
		{
			events.push_back("claim:none");
			return false;
		}
		events.push_back("claim");
		const size_t count = std::min(batchPerClaim, claimsRemaining);
		for (size_t i = 0; i < count; ++i)
		{
			Member member;
			const int64_t id = static_cast<int64_t>(nextMessage++);
			member.pending.job.fileId = id;
			member.pending.job.messageId = "<a" + std::to_string(id) + "@test>";
			member.pending.job.groups = jobGroups;
			lease.members.push_back(std::move(member));
			--claimsRemaining;
		}
		return true;
	}

	void Finish(LeaseState& lease) override
	{
		events.push_back("finish");
		if (!lease.members.empty())
		{
			finishedOutcomes.push_back(lease.members.front().outcome);
			lease.members.pop_front();
		}
	}

	void DialRefused(LeaseState&, const SessionOutcome& outcome) override
	{
		events.push_back("dialRefused");
		lastDialRefused = outcome;
	}

	void ServerFailed(LeaseState&, Error, const ServerReply&) override {}
	void RedialStarted(LeaseState& lease) override
	{
		events.push_back("redialStarted");
		lease.reservation.probing = true;
	}

	void ProbeEnded(LeaseState& lease, bool dialed) override
	{
		events.push_back(dialed ? "probeEnded:true" : "probeEnded:false");
		lease.reservation.probing = false;
	}

	std::optional<PipelineMode> PipeliningRefused(int serverId) override
	{
		events.push_back("pipeliningRefused:" + std::to_string(serverId));
		return refusedResult;
	}

	void PipeliningAccepted(int serverId) override
	{
		events.push_back("pipeliningAccepted:" + std::to_string(serverId));
	}

	bool BodyUnsupported(int serverId) override { return bodyUnsupported.contains(serverId); }

	bool BodyRejected(int serverId) override
	{
		++bodyRejectedCalls;
		return bodyUnsupported.insert(serverId).second;
	}

	void PostPump() override { events.push_back("postPump"); }

	void Canceled(LeaseState&, const ArticleReport& report) override
	{
		events.push_back("canceled");
		lastCanceled = report;
	}

	std::vector<std::string> events;
	std::vector<Outcome> finishedOutcomes;
	std::set<int> bodyUnsupported;
	size_t bodyRejectedCalls{0};
	size_t claimsRemaining{1};
	size_t batchPerClaim{1};
	size_t nextMessage{1};
	std::optional<PipelineMode> refusedResult;
	std::optional<SessionOutcome> lastDialRefused;
	std::optional<ArticleReport> lastCanceled;
};

struct AttemptFixture
{
	AttemptFixture()
	{
		auto owned = std::make_unique<ScriptFactory>();
		factory = owned.get();
		connectors = std::move(owned);
		sinkFactory = [](const ArticleJob&) -> std::unique_ptr<ArticleSink> { return std::make_unique<NullSink>(); };
	}

	AttemptDeps Deps(std::chrono::seconds idleProbeAfter = 30s)
	{
		return AttemptDeps{
			.idleProbeAfter = idleProbeAfter,
			.connectors = connectors,
			.sinkFactory = sinkFactory,
			.outages = outages,
			.rateLimiter = rateLimiter,
			.onReceivedBytes = onReceivedBytes,
			.crcCheck = true,
			.rawArticle = true,
		};
	}

	std::unique_ptr<ConnectorFactory> connectors;
	ScriptFactory* factory{nullptr};
	SinkFactory sinkFactory;
	ServerOutageLog outages;
	RateLimiter rateLimiter{0};
	std::function<void(int, size_t)> onReceivedBytes;
};

ServerCheck TestServer()
{
	ServerCheck server;
	server.name = "test";
	server.host = "test";
	server.port = 119;
	server.joinGroup = true;
	server.timeout = 5s;
	server.dialTimeout = 5s;
	return server;
}

LeaseState MakeLease(asio::io_context& ctx, size_t maxWindow = 1)
{
	LeaseState lease;
	lease.serverId = 1;
	lease.connect = TestServer();
	lease.slot.executor = ctx.get_executor();
	lease.slot.connection = std::make_unique<ConnectionSlot>(maxWindow);
	lease.slot.idleSince = std::chrono::steady_clock::now();
	return lease;
}

LeaseState MakeLease(asio::io_context& ctx, PipelineLimits limits)
{
	LeaseState lease;
	lease.serverId = 1;
	lease.connect = TestServer();
	lease.slot.executor = ctx.get_executor();
	lease.slot.connection = std::make_unique<ConnectionSlot>(limits);
	lease.slot.idleSince = std::chrono::steady_clock::now();
	return lease;
}

const std::string Greeting = "200 test ready\r\n";
const std::string GroupJoined = "211 1 1 1 alt.binaries.test\r\n";
const std::string Body = "hello\r\n.\r\n";

} // namespace

BOOST_AUTO_TEST_CASE(ArticleAttempt_HostSeesFreshDialClaimFinishAndExhaustedClaim)
{
	asio::io_context ctx;
	AttemptFixture fixture;
	RecordingHost host;
	LeaseState lease = MakeLease(ctx);
	lease.reservation.probing = true;
	fixture.factory->AddScript(Greeting + GroupJoined + "220 0 <a1@test>\r\n" + Body);

	RunBlocking(ctx,
				[&]() -> Awaitable<void>
				{
					ArticleAttempt attempt(host, fixture.Deps());
					co_await attempt.Run(lease);
				}());

	const std::vector<std::string> expected{"probeEnded:true", "postPump", "claim", "finish", "claim:none"};
	BOOST_CHECK_EQUAL_COLLECTIONS(host.events.begin(), host.events.end(), expected.begin(), expected.end());
	BOOST_REQUIRE_EQUAL(fixture.factory->transports.size(), 1u);
	BOOST_CHECK_EQUAL(fixture.factory->transports[0]->Sent(),
					  "GROUP alt.binaries.test\r\nARTICLE <a1@test>\r\n");
	BOOST_REQUIRE_EQUAL(host.finishedOutcomes.size(), 1u);
	BOOST_CHECK(host.finishedOutcomes[0] == Outcome::Finished);
}

BOOST_AUTO_TEST_CASE(ArticleAttempt_HostGetsDialRefusedWhenDialFails)
{
	asio::io_context ctx;
	AttemptFixture fixture;
	RecordingHost host;
	LeaseState lease = MakeLease(ctx);
	lease.reservation.probing = true;
	fixture.factory->AddMakeError(Error::Timeout);

	RunBlocking(ctx,
				[&]() -> Awaitable<void>
				{
					ArticleAttempt attempt(host, fixture.Deps());
					co_await attempt.Run(lease);
				}());

	BOOST_REQUIRE_EQUAL(host.events.size(), 1u);
	BOOST_CHECK_EQUAL(host.events[0], "dialRefused");
	BOOST_REQUIRE(host.lastDialRefused.has_value());
	BOOST_CHECK(host.lastDialRefused->phase == Phase::Connect);
	BOOST_CHECK(host.lastDialRefused->error == Error::Timeout);

	// A connector whose Connect() fails takes the same host path with its error.
	AttemptFixture secondFixture;
	RecordingHost secondHost;
	LeaseState secondLease = MakeLease(ctx);
	secondLease.reservation.probing = true;
	secondFixture.factory->AddConnectError(Error::ConnectionLost);

	RunBlocking(ctx,
				[&]() -> Awaitable<void>
				{
					ArticleAttempt attempt(secondHost, secondFixture.Deps());
					co_await attempt.Run(secondLease);
				}());

	BOOST_REQUIRE_EQUAL(secondHost.events.size(), 1u);
	BOOST_CHECK_EQUAL(secondHost.events[0], "dialRefused");
	BOOST_REQUIRE(secondHost.lastDialRefused.has_value());
	BOOST_CHECK(secondHost.lastDialRefused->phase == Phase::Connect);
	BOOST_CHECK(secondHost.lastDialRefused->error == Error::ConnectionLost);
}

BOOST_AUTO_TEST_CASE(ArticleAttempt_WithoutJoinGroupSendsNoGroup)
{
	asio::io_context ctx;
	AttemptFixture fixture;
	RecordingHost host;
	LeaseState lease = MakeLease(ctx);
	lease.connect.joinGroup = false;
	lease.reservation.probing = true;
	fixture.factory->AddScript(Greeting + "220 0 <a1@test>\r\n" + Body);

	RunBlocking(ctx,
				[&]() -> Awaitable<void>
				{
					ArticleAttempt attempt(host, fixture.Deps());
					co_await attempt.Run(lease);
				}());

	BOOST_REQUIRE_EQUAL(host.finishedOutcomes.size(), 1u);
	BOOST_CHECK(host.finishedOutcomes[0] == Outcome::Finished);
	BOOST_REQUIRE_EQUAL(fixture.factory->transports.size(), 1u);
	BOOST_CHECK_EQUAL(fixture.factory->transports[0]->Sent(), "ARTICLE <a1@test>\r\n");
}

BOOST_AUTO_TEST_CASE(ArticleAttempt_JoinGroupTriesEveryGroupOfTheFile)
{
	asio::io_context ctx;
	AttemptFixture fixture;
	RecordingHost host;
	host.jobGroups = {"alt.missing", "alt.binaries.test"};
	LeaseState lease = MakeLease(ctx);
	lease.reservation.probing = true;
	fixture.factory->AddScript(Greeting + "411 no such group\r\n" + GroupJoined + "220 0 <a1@test>\r\n" + Body);

	RunBlocking(ctx,
				[&]() -> Awaitable<void>
				{
					ArticleAttempt attempt(host, fixture.Deps());
					co_await attempt.Run(lease);
				}());

	BOOST_REQUIRE_EQUAL(host.finishedOutcomes.size(), 1u);
	BOOST_CHECK(host.finishedOutcomes[0] == Outcome::Finished);
	BOOST_REQUIRE_EQUAL(fixture.factory->transports.size(), 1u);
	BOOST_CHECK_EQUAL(fixture.factory->transports[0]->Sent(),
					  "GROUP alt.missing\r\nGROUP alt.binaries.test\r\nARTICLE <a1@test>\r\n");
}

BOOST_AUTO_TEST_CASE(ArticleAttempt_HostSeesRedialStartedAfterStaleProbeLoss)
{
	asio::io_context ctx;
	AttemptFixture fixture;
	RecordingHost host;
	LeaseState lease = MakeLease(ctx);
	lease.reservation.probing = true;
	fixture.factory->AddScript(Greeting + GroupJoined + "220 0 <a1@test>\r\n" + Body);

	auto staleTransport = std::make_shared<ScriptTransport>(Greeting, Error::ConnectionLost);
	ScriptConnector staleConnector(staleTransport);
	SessionOutcome opened;
	RunBlocking(ctx,
				[&]() -> Awaitable<void>
				{
					opened = co_await lease.slot.connection->Open(staleConnector, "", "", 5s, {});
				}());
	BOOST_REQUIRE(opened.Ok());
	lease.slot.idleSince = std::chrono::steady_clock::now() - 10s;

	RunBlocking(ctx,
				[&]() -> Awaitable<void>
				{
					ArticleAttempt attempt(host, fixture.Deps(1s));
					co_await attempt.Run(lease);
				}());

	const std::vector<std::string> expected{"redialStarted", "probeEnded:true", "postPump", "claim", "finish",
											"claim:none"};
	BOOST_CHECK_EQUAL_COLLECTIONS(host.events.begin(), host.events.end(), expected.begin(), expected.end());
	BOOST_CHECK_EQUAL(staleTransport->Sent(), "DATE\r\n");
	BOOST_REQUIRE_EQUAL(fixture.factory->transports.size(), 1u);
	BOOST_CHECK_EQUAL(fixture.factory->transports[0]->Sent(),
					  "GROUP alt.binaries.test\r\nARTICLE <a1@test>\r\n");
}

// A session reused after sitting idle past the probe boundary forgets its old body times: they describe a path
// that may be gone.
BOOST_AUTO_TEST_CASE(ArticleAttempt_IdleReuseRelearnsBodyTime)
{
	asio::io_context ctx;
	AttemptFixture fixture;
	RecordingHost host;
	LeaseState lease = MakeLease(ctx, PipelineLimits{1, MAX_PIPELINE_DEPTH});
	auto transport = std::make_shared<ScriptTransport>(Greeting + "111 20260101000000\r\n" + GroupJoined +
													   "220 0 <a1@test>\r\n" + Body);
	ScriptConnector connector(transport);
	SessionOutcome opened;
	RunBlocking(ctx,
				[&]() -> Awaitable<void>
				{
					opened = co_await lease.slot.connection->Open(connector, "", "", 5s, {});
				}());
	BOOST_REQUIRE(opened.Ok());
	lease.slot.connection->Pipeline().RecordBody(10000ms, 5000ms);
	lease.slot.idleSince = std::chrono::steady_clock::now() - 10s;

	RunBlocking(ctx,
				[&]() -> Awaitable<void>
				{
					ArticleAttempt attempt(host, fixture.Deps(1s));
					co_await attempt.Run(lease);
				}());

	BOOST_CHECK_EQUAL(transport->Sent(), "DATE\r\nGROUP alt.binaries.test\r\nARTICLE <a1@test>\r\n");
	BOOST_CHECK_LT(lease.slot.connection->Pipeline().BodyUs(), 1000000u);
}

// Ordinary reuse, inside the probe boundary, keeps the body times the session has learned.
BOOST_AUTO_TEST_CASE(ArticleAttempt_ReuseWithinBoundaryKeepsBodyTime)
{
	asio::io_context ctx;
	AttemptFixture fixture;
	RecordingHost host;
	LeaseState lease = MakeLease(ctx, PipelineLimits{1, MAX_PIPELINE_DEPTH});
	auto transport = std::make_shared<ScriptTransport>(Greeting + GroupJoined + "220 0 <a1@test>\r\n" + Body);
	ScriptConnector connector(transport);
	SessionOutcome opened;
	RunBlocking(ctx,
				[&]() -> Awaitable<void>
				{
					opened = co_await lease.slot.connection->Open(connector, "", "", 5s, {});
				}());
	BOOST_REQUIRE(opened.Ok());
	lease.slot.connection->Pipeline().RecordBody(10000ms, 5000ms);
	lease.slot.idleSince = std::chrono::steady_clock::now() - 10s;

	RunBlocking(ctx,
				[&]() -> Awaitable<void>
				{
					ArticleAttempt attempt(host, fixture.Deps(30s));
					co_await attempt.Run(lease);
				}());

	BOOST_CHECK_EQUAL(transport->Sent(), "GROUP alt.binaries.test\r\nARTICLE <a1@test>\r\n");
	BOOST_CHECK_GE(lease.slot.connection->Pipeline().BodyUs(), 2500000u);
}

BOOST_AUTO_TEST_CASE(ArticleAttempt_HostSeesProbeEndedFalseForReusedProbingSession)
{
	asio::io_context ctx;
	AttemptFixture fixture;
	RecordingHost host;
	LeaseState lease = MakeLease(ctx);
	lease.reservation.probing = true;

	auto transport = std::make_shared<ScriptTransport>(Greeting + GroupJoined + "220 0 <a1@test>\r\n" + Body);
	ScriptConnector connector(transport);
	SessionOutcome opened;
	RunBlocking(ctx,
				[&]() -> Awaitable<void>
				{
					opened = co_await lease.slot.connection->Open(connector, "", "", 5s, {});
				}());
	BOOST_REQUIRE(opened.Ok());

	RunBlocking(ctx,
				[&]() -> Awaitable<void>
				{
					ArticleAttempt attempt(host, fixture.Deps());
					co_await attempt.Run(lease);
				}());

	const std::vector<std::string> expected{"probeEnded:false", "claim", "finish", "claim:none"};
	BOOST_CHECK_EQUAL_COLLECTIONS(host.events.begin(), host.events.end(), expected.begin(), expected.end());
	BOOST_CHECK(fixture.factory->transports.empty());
	BOOST_CHECK_EQUAL(transport->Sent(), "GROUP alt.binaries.test\r\nARTICLE <a1@test>\r\n");
}

BOOST_AUTO_TEST_CASE(ArticleAttempt_HostSeesPipeliningRefusedAfterPipelinedArticlesSettle)
{
	asio::io_context ctx;
	AttemptFixture fixture;
	RecordingHost host;
	host.claimsRemaining = 2;
	host.batchPerClaim = 2;
	host.refusedResult = PipelineMode::Auto;
	LeaseState lease = MakeLease(ctx, PipelineLimits{2, 2});
	lease.reservation.probing = true;
	fixture.factory->AddScript(Greeting + GroupJoined + "220 0 <a1@test>\r\n" + Body +
							   "500 command not recognized\r\n");

	RunBlocking(ctx,
				[&]() -> Awaitable<void>
				{
					ArticleAttempt attempt(host, fixture.Deps());
					co_await attempt.Run(lease);
				}());

	const std::vector<std::string> expected{"probeEnded:true", "postPump", "claim", "finish", "claim:none",
											"finish", "pipeliningRefused:1"};
	BOOST_CHECK_EQUAL_COLLECTIONS(host.events.begin(), host.events.end(), expected.begin(), expected.end());
	BOOST_REQUIRE_EQUAL(host.finishedOutcomes.size(), 2u);
	BOOST_CHECK(host.finishedOutcomes[0] == Outcome::Finished);
	BOOST_CHECK(host.finishedOutcomes[1] == Outcome::NotAttempted);
}

BOOST_AUTO_TEST_CASE(ArticleAttempt_HostSeesPipeliningAcceptedAfterCompletedPipelinedArticles)
{
	asio::io_context ctx;
	AttemptFixture fixture;
	RecordingHost host;
	host.claimsRemaining = 2;
	host.batchPerClaim = 2;
	LeaseState lease = MakeLease(ctx, PipelineLimits{2, 2});
	lease.reservation.probing = true;
	fixture.factory->AddScript(Greeting + GroupJoined + "220 0 <a1@test>\r\n" + Body +
							   "220 0 <a2@test>\r\nhello\r\n.\r\n");

	RunBlocking(ctx,
				[&]() -> Awaitable<void>
				{
					ArticleAttempt attempt(host, fixture.Deps());
					co_await attempt.Run(lease);
				}());

	const std::vector<std::string> expected{"probeEnded:true", "postPump", "claim", "finish", "claim:none",
											"finish", "claim:none", "pipeliningAccepted:1"};
	BOOST_CHECK_EQUAL_COLLECTIONS(host.events.begin(), host.events.end(), expected.begin(), expected.end());
	BOOST_REQUIRE_EQUAL(host.finishedOutcomes.size(), 2u);
	BOOST_CHECK(host.finishedOutcomes[0] == Outcome::Finished);
	BOOST_CHECK(host.finishedOutcomes[1] == Outcome::Finished);
	BOOST_REQUIRE_EQUAL(fixture.factory->transports.size(), 1u);
	BOOST_CHECK_EQUAL(fixture.factory->transports[0]->Sent(),
					  "GROUP alt.binaries.test\r\nARTICLE <a1@test>\r\nARTICLE <a2@test>\r\n");
}

BOOST_AUTO_TEST_CASE(ArticleAttempt_BodyRejectedMarksServerAndRetriesWithArticle)
{
	asio::io_context ctx;
	AttemptFixture fixture;
	RecordingHost host;
	LeaseState lease = MakeLease(ctx);
	lease.reservation.probing = true;

	const std::string payload = yenc_fixtures::MakePayload();
	const uint32_t crc = yenc_fixtures::Crc32Of(payload);
	const std::string article =
		"220 0 <a2@test>\r\nSubject: test\r\nFrom: " + std::string(47, 'x') + "\r\n\r\n" +
		yenc_fixtures::MakeArticle(payload, 1, crc);
	fixture.factory->AddScript(Greeting + GroupJoined + "500 command not recognized\r\n" + article);

	AttemptDeps deps = fixture.Deps();
	deps.rawArticle = false;
	RunBlocking(ctx,
				[&]() -> Awaitable<void>
				{
					ArticleAttempt attempt(host, deps);
					co_await attempt.Run(lease);
				}());

	BOOST_CHECK_EQUAL(host.bodyRejectedCalls, 1u);
	BOOST_CHECK(host.bodyUnsupported.contains(1));
	BOOST_REQUIRE_EQUAL(host.finishedOutcomes.size(), 1u);
	BOOST_CHECK(host.finishedOutcomes[0] == Outcome::NotAttempted);
	BOOST_REQUIRE_EQUAL(fixture.factory->transports.size(), 1u);
	BOOST_CHECK_EQUAL(fixture.factory->transports[0]->Sent(),
					  "GROUP alt.binaries.test\r\nBODY <a1@test>\r\n");
	BOOST_CHECK(lease.slot.connection->IsOpen());

	// The requeued article is retried on the same server, now with ARTICLE on the still-open session.
	LeaseState retry = MakeLease(ctx);
	retry.slot.connection = std::move(lease.slot.connection);
	retry.slot.idleSince = std::chrono::steady_clock::now();
	host.claimsRemaining = 1;
	RunBlocking(ctx,
				[&]() -> Awaitable<void>
				{
					ArticleAttempt attempt(host, deps);
					co_await attempt.Run(retry);
				}());

	BOOST_CHECK_EQUAL(host.bodyRejectedCalls, 1u);
	BOOST_REQUIRE_EQUAL(host.finishedOutcomes.size(), 2u);
	BOOST_CHECK(host.finishedOutcomes[1] == Outcome::Finished);
	BOOST_CHECK_EQUAL(fixture.factory->transports[0]->Sent(),
					  "GROUP alt.binaries.test\r\nBODY <a1@test>\r\nARTICLE <a2@test>\r\n");
}

BOOST_AUTO_TEST_CASE(ArticleAttempt_HostSeesCanceledReportOnCanceledSession)
{
	asio::io_context ctx;
	AttemptFixture fixture;
	RecordingHost host;
	LeaseState lease = MakeLease(ctx);
	lease.reservation.probing = true;
	fixture.factory->AddScript(Greeting + GroupJoined, Error::Canceled);

	RunBlocking(ctx,
				[&]() -> Awaitable<void>
				{
					ArticleAttempt attempt(host, fixture.Deps());
					co_await attempt.Run(lease);
				}());

	const std::vector<std::string> expected{"probeEnded:true", "postPump", "claim", "canceled"};
	BOOST_CHECK_EQUAL_COLLECTIONS(host.events.begin(), host.events.end(), expected.begin(), expected.end());
	BOOST_REQUIRE(host.lastCanceled.has_value());
	BOOST_CHECK(host.lastCanceled->IsCanceled());
	BOOST_CHECK(host.lastCanceled->outcome == ArticleOutcome::Pending);
	BOOST_CHECK(host.lastCanceled->error == Error::Canceled);
}

BOOST_AUTO_TEST_CASE(ArticleAttempt_ConnectionLimitDuringArticleIsNotCharged)
{
	asio::io_context ctx;
	AttemptFixture fixture;
	RecordingHost host;
	LeaseState lease = MakeLease(ctx);
	lease.reservation.probing = true;
	fixture.factory->AddScript(Greeting + GroupJoined + "502 Too many connections\r\n");

	RunBlocking(ctx,
				[&]() -> Awaitable<void>
				{
					ArticleAttempt attempt(host, fixture.Deps());
					co_await attempt.Run(lease);
				}());

	BOOST_REQUIRE_EQUAL(lease.members.size(), 1u);
	BOOST_CHECK(lease.members.front().decided);
	BOOST_CHECK(lease.members.front().outcome == Outcome::ConnectionLimited);
	BOOST_CHECK(lease.members.front().report.error == Error::NntpPermissionDenied);
	BOOST_CHECK(lease.members.front().report.reply.code == 502);
}

// A Close(false) that throws must not skip the remaining unsettled sinks; the first failure is reported.
BOOST_AUTO_TEST_CASE(ArticleAttempt_CloseFailureStillClosesEveryUnsettledSink)
{
	asio::io_context ctx;
	AttemptFixture fixture;
	auto closes = std::make_shared<std::vector<bool>>();
	fixture.sinkFactory = [closes](const ArticleJob&)
	{ return std::make_unique<ControlledSink>(closes, false, true); };
	RecordingHost host;
	host.claimsRemaining = 2;
	host.batchPerClaim = 2;
	LeaseState lease = MakeLease(ctx, PipelineLimits{2, 2});
	lease.reservation.probing = true;
	fixture.factory->AddScript(Greeting + GroupJoined, Error::ConnectionLost);

	BOOST_CHECK_THROW(RunBlocking(ctx,
								  [&]() -> Awaitable<void>
								  {
									  ArticleAttempt attempt(host, fixture.Deps());
									  co_await attempt.Run(lease);
								  }()),
					  std::runtime_error);
	BOOST_REQUIRE_EQUAL(closes->size(), 2U);
	BOOST_CHECK(!(*closes)[0]);
	BOOST_CHECK(!(*closes)[1]);
}

// The failure that ended the fetch is the one reported; a failure while closing the sinks is dropped.
BOOST_AUTO_TEST_CASE(ArticleAttempt_FetchFailureIsPreferredOverCloseFailure)
{
	asio::io_context ctx;
	AttemptFixture fixture;
	auto closes = std::make_shared<std::vector<bool>>();
	fixture.sinkFactory = [closes](const ArticleJob&)
	{ return std::make_unique<ControlledSink>(closes, true, true); };
	RecordingHost host;
	LeaseState lease = MakeLease(ctx);
	lease.reservation.probing = true;
	fixture.factory->AddScript(Greeting + GroupJoined + "220 0 <a1@test>\r\n" + Body);

	BOOST_CHECK_EXCEPTION(RunBlocking(ctx,
									  [&]() -> Awaitable<void>
									  {
										  ArticleAttempt attempt(host, fixture.Deps());
										  co_await attempt.Run(lease);
									  }()),
						  std::runtime_error,
						  [](const std::runtime_error& error) { return std::string_view(error.what()) == "begin failed"; });
	BOOST_REQUIRE_EQUAL(closes->size(), 1U);
	BOOST_CHECK(!(*closes)[0]);
}

BOOST_AUTO_TEST_SUITE_END()
