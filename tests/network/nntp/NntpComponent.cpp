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
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */


#include "nzbget.h"

#include "../TestSupport.h"
#include "YencFixtures.h"

#include <boost/test/unit_test.hpp>

#include <atomic>
#include <chrono>
#include <memory>
#include <optional>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "ArticleOutput.h"
#include "Async.h"
#include "daemon/network/NetworkComponent.h"
#include "daemon/network/nntp/ArticleService.h"
#include "daemon/network/nntp/NntpComponent.h"

static_assert(std::is_abstract_v<network::nntp::ArticleService>,
			  "ArticleService must be a pure-virtual queue-facing port");
static_assert(std::has_virtual_destructor_v<network::nntp::ArticleService>,
			  "ArticleService must support destruction through the port");
static_assert(std::is_base_of_v<network::nntp::ArticleService, network::nntp::NntpComponent>,
			  "NntpComponent must implement ArticleService");
static_assert(std::is_convertible_v<network::nntp::NntpComponent*, network::nntp::ArticleService*>,
			  "NntpComponent must publicly derive from ArticleService");
static_assert(std::is_same_v<decltype(&network::nntp::ArticleService::Capacity),
							 size_t (network::nntp::ArticleService::*)() const>,
			  "ArticleService::Capacity must be const");

using namespace network;
using namespace std::chrono_literals;

BOOST_AUTO_TEST_SUITE(NntpComponentSuite)

namespace
{

struct NntpFixture
{
	async::ExecutorPool pool{1};
	NetworkComponent network{NetworkComponent::Config{.certCheck = false}, pool.Next()};
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool,
								  std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0),
								  {.submitCapacity = 2}};

	nntp::ServerCheck Check(uint16_t port) const
	{
		nntp::ServerCheck check;
		check.host = "127.0.0.1";
		check.port = port;
		check.tls = false;
		check.joinGroup = true;
		check.timeout = 5s;
		return check;
	}

	nntp::ServerConfig Server(int id, uint16_t port) const
	{
		nntp::ServerConfig server;
		server.view.id = id;
		server.view.level = 0;
		server.connect = Check(port);
		server.maxConnections = 1;
		return server;
	}
};

nntp::ArticleJob Job(int64_t fileId, const char* messageId)
{
	return nntp::ArticleJob{fileId, messageId, {"alt.binaries.test"}};
}

// Discards every article; the tests only check the completions.
class NullSink final : public nntp::ArticleSink
{
public:
	Awaitable<Result<void>> Begin(const nntp::ArticleMeta&, int64_t) override { co_return Result<void>{}; }
	Awaitable<Result<void>> Write(std::span<const char>) override { co_return Result<void>{}; }
	Awaitable<void> Close(bool) override { co_return; }

	Awaitable<Result<void>> End(const nntp::ArticleMeta&) override { co_return Result<void>{}; }
};

nntp::SinkFactory NullSinks()
{
	return [](const nntp::ArticleJob&) { return std::make_unique<NullSink>(); };
}

} // namespace

// The queue-facing port owns the drained results: TakeCompletions returns them once and leaves neither a second copy
// in the port nor the concrete completion queue. Submit, Capacity, CancelFile and the listener also work through it.
BOOST_FIXTURE_TEST_CASE(ArticleService_PortSubmitCancelTakeOwnedResultsAndListener, NntpFixture)
{
	nntp::ArticleService& service = component;
	std::atomic<int> progress{0};
	service.SetProgressListener([&progress] { ++progress; });

	BOOST_CHECK_EQUAL(service.Capacity(), 2U);
	BOOST_CHECK(service.Submit(Job(1, "a@x")));
	BOOST_CHECK(service.Submit(Job(2, "b@x")));
	BOOST_CHECK(!service.Submit(Job(3, "c@x")));
	BOOST_CHECK_EQUAL(service.Capacity(), 0U);

	service.CancelFile(1);
	BOOST_CHECK_EQUAL(progress.load(), 1);
	BOOST_CHECK_EQUAL(service.Capacity(), 1U);

	service.SetProgressListener({});
	service.CancelFile(2);
	BOOST_CHECK_EQUAL(progress.load(), 1); // the cleared listener is not called again
	BOOST_CHECK_EQUAL(service.Capacity(), 2U);

	auto results = service.TakeCompletions();
	BOOST_REQUIRE_EQUAL(results.size(), 2U);
	BOOST_CHECK_EQUAL(results[0].fileId, 1);
	BOOST_CHECK_EQUAL(results[0].messageId, "a@x");
	BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::Canceled);
	BOOST_CHECK_EQUAL(results[1].fileId, 2);
	BOOST_CHECK_EQUAL(results[1].messageId, "b@x");
	BOOST_CHECK(results[1].report.outcome == nntp::ArticleOutcome::Canceled);
	BOOST_CHECK(service.TakeCompletions().empty());
	BOOST_CHECK(component.Completions().Drain().empty());
	component.Stop();
}

BOOST_FIXTURE_TEST_CASE(ArticleService_PortCancelFilesDrainsListedQueuedFiles, NntpFixture)
{
	async::ExecutorPool control{1};
	nntp::NntpComponent wide{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
							 control.At(0), {.submitCapacity = 3}};
	nntp::ArticleService& service = wide;
	BOOST_REQUIRE(service.Submit(Job(1, "a@x")));
	BOOST_REQUIRE(service.Submit(Job(2, "b@x")));
	BOOST_REQUIRE(service.Submit(Job(3, "c@x")));

	const std::vector<int64_t> files = {2, 1};
	service.CancelFiles(files);

	BOOST_CHECK_EQUAL(service.Capacity(), 2U);
	auto results = service.TakeCompletions();
	BOOST_REQUIRE_EQUAL(results.size(), 2U);
	BOOST_CHECK_EQUAL(results[0].messageId, "a@x");
	BOOST_CHECK_EQUAL(results[1].messageId, "b@x");
	BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::Canceled);
	BOOST_CHECK(results[1].report.outcome == nntp::ArticleOutcome::Canceled);
	BOOST_CHECK(service.TakeCompletions().empty());
	BOOST_CHECK(wide.Completions().Drain().empty());
	wide.Stop();
}

BOOST_FIXTURE_TEST_CASE(ArticleService_PortWithdrawFilesDrainsListedQueuedFiles, NntpFixture)
{
	async::ExecutorPool control{1};
	nntp::NntpComponent wide{pool,
							 std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
							 control.At(0),
							 {.submitCapacity = 3}};
	nntp::ArticleService& service = wide;
	BOOST_REQUIRE(service.Submit(Job(1, "a@x")));
	BOOST_REQUIRE(service.Submit(Job(2, "b@x")));
	BOOST_REQUIRE(service.Submit(Job(3, "c@x")));

	const std::vector<int64_t> files = {2, 1};
	service.WithdrawFiles(files);

	BOOST_CHECK_EQUAL(service.Capacity(), 2U);
	auto results = service.TakeCompletions();
	BOOST_REQUIRE_EQUAL(results.size(), 2U);
	BOOST_CHECK_EQUAL(results[0].messageId, "a@x");
	BOOST_CHECK_EQUAL(results[1].messageId, "b@x");
	BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::Canceled);
	BOOST_CHECK(results[1].report.outcome == nntp::ArticleOutcome::Canceled);
	BOOST_CHECK(service.TakeCompletions().empty());
	BOOST_CHECK(wide.Completions().Drain().empty());
	wide.Stop();
}

BOOST_FIXTURE_TEST_CASE(NntpComponent_SubmitStopsAtCapacity, NntpFixture)
{
	BOOST_CHECK(component.Submit(Job(1, "a@x")));
	BOOST_CHECK(component.Submit(Job(1, "b@x")));
	BOOST_CHECK(!component.Submit(Job(1, "c@x")));
	BOOST_CHECK_EQUAL(component.Capacity(), 0U);
}

BOOST_FIXTURE_TEST_CASE(NntpComponent_CancelFileReportsItsQueuedJobsCanceled, NntpFixture)
{
	BOOST_CHECK(component.Submit(Job(1, "a@x")));
	BOOST_CHECK(component.Submit(Job(2, "b@x")));

	component.CancelFile(1);

	BOOST_CHECK_EQUAL(component.Capacity(), 1U);
	auto results = component.Completions().Drain();
	BOOST_REQUIRE_EQUAL(results.size(), 1U);
	BOOST_CHECK_EQUAL(results[0].messageId, "a@x");
	BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::Canceled);
}

// A file paused or moved down the queue gives its waiting jobs back; the jobs of other files keep their place.
BOOST_FIXTURE_TEST_CASE(NntpComponent_CancelFileReportsOnlyTheFilesWaitingJobsCanceled, NntpFixture)
{
	BOOST_CHECK(component.Submit(Job(1, "a@x")));
	BOOST_CHECK(component.Submit(Job(2, "b@x")));

	component.CancelFile(1);

	BOOST_CHECK_EQUAL(component.Capacity(), 1U);
	auto results = component.Completions().Drain();
	BOOST_REQUIRE_EQUAL(results.size(), 1U);
	BOOST_CHECK_EQUAL(results[0].messageId, "a@x");
	BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::Canceled);
}

// One call drops the queued jobs of every listed file, whatever the order of the list; the other file stays queued.
BOOST_FIXTURE_TEST_CASE(NntpComponent_CancelFilesDrainsQueuedJobsOfEveryListedFile, NntpFixture)
{
	async::ExecutorPool control{1};
	nntp::NntpComponent wide{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
							 control.At(0), {.submitCapacity = 3}};
	BOOST_REQUIRE(wide.Submit(Job(1, "a@x")));
	BOOST_REQUIRE(wide.Submit(Job(2, "b@x")));
	BOOST_REQUIRE(wide.Submit(Job(3, "c@x")));

	const std::vector<int64_t> files = {2, 1};
	wide.CancelFiles(files);

	BOOST_CHECK_EQUAL(wide.Capacity(), 2U);
	auto results = wide.Completions().Drain();
	BOOST_REQUIRE_EQUAL(results.size(), 2U);
	BOOST_CHECK_EQUAL(results[0].messageId, "a@x");
	BOOST_CHECK_EQUAL(results[1].messageId, "b@x");
	BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::Canceled);
	BOOST_CHECK(results[1].report.outcome == nntp::ArticleOutcome::Canceled);
}

// A component started with no servers has nothing to download from: the queue must not feed it articles that would
// only wait. A server added later makes it usable again.
BOOST_FIXTURE_TEST_CASE(NntpComponent_NoServersConfiguredIsNotUsable, NntpFixture)
{
	nntp::NntpComponentConfig config;
	config.submitCapacity = 2;
	config.sinkFactory = NullSinks();
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};
	BOOST_CHECK(!component.HasUsableServer());

	component.SetServers({Server(1, 1)});
	BOOST_CHECK(component.HasUsableServer());
	component.Stop();
}

// A quota-blocked server counts as inactive: the component must not report a usable server for it.
BOOST_FIXTURE_TEST_CASE(NntpComponent_QuotaBlockedServerIsNotUsable, NntpFixture)
{
	async::ExecutorPool control{1};
	nntp::NntpComponentConfig config;
	config.submitCapacity = 2;
	config.sinkFactory = NullSinks();
	auto server = Server(1, 1);
	server.view.quotaBlocked = true;
	config.servers = {server};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};
	BOOST_CHECK(!component.HasUsableServer());

	server.view.quotaBlocked = false;
	component.SetServers({server});
	BOOST_CHECK(component.HasUsableServer());
	component.Stop();
}

BOOST_FIXTURE_TEST_CASE(NntpComponent_StopCancelsQueuedJobsAndRejectsSubmit, NntpFixture)
{
	BOOST_CHECK(component.Submit(Job(1, "a@x")));

	component.Stop();

	BOOST_CHECK(!component.Submit(Job(1, "b@x")));
	auto results = component.Completions().Drain();
	BOOST_REQUIRE_EQUAL(results.size(), 1U);
	BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::Canceled);
}

// Withdrawing one file leaves the other jobs in queue order: that is the order the network queue hands them out.
BOOST_FIXTURE_TEST_CASE(NntpComponent_WithdrawQueuedLeavesRemainingJobsInQueueOrder, NntpFixture)
{
	async::ExecutorPool control{1};
	nntp::NntpComponentConfig config;
	config.submitCapacity = 4;
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};
	BOOST_REQUIRE(component.Submit(Job(1, "a@x")));
	BOOST_REQUIRE(component.Submit(Job(2, "b@x")));
	BOOST_REQUIRE(component.Submit(Job(1, "c@x")));
	BOOST_REQUIRE(component.Submit(Job(3, "d@x")));

	component.CancelFile(1);
	component.Stop(); // reports the jobs still queued, in queue order

	auto results = component.Completions().Drain();
	BOOST_REQUIRE_EQUAL(results.size(), 4U);
	BOOST_CHECK_EQUAL(results[0].messageId, "a@x");
	BOOST_CHECK_EQUAL(results[1].messageId, "c@x");
	BOOST_CHECK_EQUAL(results[2].messageId, "b@x");
	BOOST_CHECK_EQUAL(results[3].messageId, "d@x");
}

BOOST_FIXTURE_TEST_CASE(NntpComponent_ServersNeedSinkFactory, NntpFixture)
{
	async::ExecutorPool control{1};
	nntp::NntpComponentConfig config;
	config.servers = {Server(1, 1)};

	BOOST_CHECK_THROW(nntp::NntpComponent(pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
										  control.At(0), std::move(config)),
					  std::invalid_argument);
}

BOOST_FIXTURE_TEST_CASE(NntpComponent_StoppedRejectsNewChecks, NntpFixture)
{
	component.Stop();
	component.Stop();

	auto result = component.TestServer(Check(1));

	BOOST_REQUIRE(!result.Ok());
	BOOST_CHECK(result.error == Error::Canceled);
}

BOOST_AUTO_TEST_CASE(NntpComponent_FileTimeKeepsItsAgeOnTheSteadyClock)
{
	constexpr int64_t DAY = 86400;
	constexpr int64_t TODAY = 20000 * DAY;
	constexpr int64_t UPTIME = 3 * DAY;
	BOOST_CHECK_EQUAL(nntp::FileTimeOnSteadyClock(TODAY - 100 * DAY, TODAY, UPTIME), UPTIME - 100 * DAY);
	BOOST_CHECK_EQUAL(nntp::FileTimeOnSteadyClock(TODAY, TODAY, UPTIME), UPTIME);
	BOOST_CHECK_EQUAL(nntp::FileTimeOnSteadyClock(0, TODAY, UPTIME), UPTIME); // unknown: counts as new
}

// The only server keeps articles for 100 days. An older one fails at once, without a connection to the server.
BOOST_FIXTURE_TEST_CASE(NntpComponent_ArticleOlderThanTheRetentionFails, NntpFixture)
{
	async::ExecutorPool control{1};
	nntp::NntpComponentConfig config;
	config.submitCapacity = 2;
	config.sinkFactory = NullSinks();
	config.servers = {Server(1, 1)};
	config.servers.front().view.retention = 100;
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	nntp::ArticleJob job = Job(1, "a@x");
	job.fileTime = static_cast<int64_t>(time(nullptr)) - 200 * 86400;
	BOOST_REQUIRE(component.Submit(std::move(job)));

	std::vector<nntp::ArticleResult> results;
	for (int i = 0; i < 100 && results.empty(); ++i)
	{
		std::this_thread::sleep_for(20ms);
		results = component.Completions().Drain();
	}
	BOOST_REQUIRE_EQUAL(results.size(), 1U);
	BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::Failed);
	BOOST_CHECK_EQUAL(results[0].serverId, 0);
	component.Stop();
}

// A pump that needs two wake-ups arms one timer for the sooner one: a second arm would otherwise replace the first.
BOOST_AUTO_TEST_CASE(NntpComponent_EarliestWakeKeepsTheSoonerDelay)
{
	using nntp::EarliestWake;
	using std::chrono::milliseconds;
	using std::chrono::seconds;
	BOOST_CHECK(EarliestWake(seconds(1), milliseconds(1500)) == milliseconds(1000));
	BOOST_CHECK(EarliestWake(milliseconds(1500), seconds(1)) == milliseconds(1000));
	BOOST_CHECK(EarliestWake(std::nullopt, milliseconds(1500)) == milliseconds(1500));
	BOOST_CHECK(EarliestWake(seconds(2), std::nullopt) == seconds(2));
	BOOST_CHECK(!EarliestWake(std::nullopt, std::nullopt).has_value());
}

namespace
{

struct Reply
{
	std::string data;
	bool close{false};
};

// A news server on its own thread: greets every session and answers each command with what the script returns.
class ScriptedServer
{
public:
	using Script = std::function<Reply(int session, std::string_view command)>;

	explicit ScriptedServer(Script script) : m_script(std::move(script))
	{
		asio::co_spawn(m_ctx, Accept(), asio::detached);
		m_thread = std::thread([this] { m_ctx.run(); });
	}

	~ScriptedServer()
	{
		m_ctx.stop();
		m_thread.join();
	}

	uint16_t Port() const { return m_acceptor.local_endpoint().port(); }

private:
	Awaitable<void> Accept()
	{
		for (int session = 0;; ++session)
		{
			tcp::socket socket = co_await m_acceptor.async_accept(asio::use_awaitable);
			asio::co_spawn(m_ctx, Serve(std::move(socket), session), asio::detached);
		}
	}

	Awaitable<void> Serve(tcp::socket socket, int session)
	{
		ErrorCode ec;
		std::string input;
		Reply reply{"200 ready\r\n"};
		while (true)
		{
			co_await asio::async_write(socket, asio::buffer(reply.data), asio::redirect_error(asio::use_awaitable, ec));
			if (ec || reply.close)
			{
				co_return;
			}
			const size_t size = co_await asio::async_read_until(socket, asio::dynamic_buffer(input), "\r\n",
																asio::redirect_error(asio::use_awaitable, ec));
			if (ec)
			{
				co_return;
			}
			const std::string command = input.substr(0, size - 2);
			input.erase(0, size);
			reply = m_script(session, command);
		}
	}

	asio::io_context m_ctx;
	tcp::acceptor m_acceptor{m_ctx, Loopback()};
	Script m_script;
	std::thread m_thread;
};

const std::string PAYLOAD(400, 'x');

Reply Article() { return {"222 0 <a@x>\r\n" + yenc_fixtures::MakeArticle(PAYLOAD)}; }

// The article a BODY command asks for: the answer has the same message-id, otherwise the client refuses it.
Reply ArticleFor(std::string_view command)
{
	return {"222 0 " + std::string(command.substr(command.find('<'))) + "\r\n" + yenc_fixtures::MakeArticle(PAYLOAD)};
}

struct DownloadFixture : NntpFixture
{
	std::atomic<size_t> received{0};

	std::vector<nntp::ArticleResult> Download(std::vector<nntp::ServerConfig> servers,
											  std::vector<nntp::ArticleJob> jobs, int64_t retryInterval = 0,
											  const std::function<void(nntp::NntpComponent&)>& afterSubmit = {},
											  bool pausedAtSubmit = false)
	{
		nntp::NntpComponentConfig config;
		config.submitCapacity = jobs.size();
		config.sinkFactory = NullSinks();
		config.articleRetries = 1;
		config.retryInterval = retryInterval;
		config.onReceivedBytes = [this](int, size_t bytes) { received += bytes; };
		config.servers = std::move(servers);
		async::ExecutorPool downloadControl{1};
		nntp::NntpComponent downloader{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
									   downloadControl.At(0), std::move(config)};
		if (pausedAtSubmit)
		{
			downloader.SetPaused(true, false);
		}
		for (nntp::ArticleJob& job : jobs)
		{
			BOOST_REQUIRE(downloader.Submit(std::move(job)));
		}
		if (afterSubmit)
		{
			afterSubmit(downloader);
		}

		std::vector<nntp::ArticleResult> results;
		const auto deadline = std::chrono::steady_clock::now() + 5s;
		while (results.size() < jobs.size() && std::chrono::steady_clock::now() < deadline)
		{
			for (nntp::ArticleResult& result : downloader.Completions().Drain())
			{
				results.push_back(std::move(result));
			}
			std::this_thread::sleep_for(5ms);
		}
		downloader.Stop();
		return results;
	}

	nntp::ServerConfig Plain(int id, uint16_t port, int level = 0) const
	{
		nntp::ServerConfig server = Server(id, port);
		server.view.level = level;
		server.connect.joinGroup = false;
		return server;
	}
};

void WaitFor(const std::atomic<bool>& flag)
{
	const auto deadline = std::chrono::steady_clock::now() + 2s;
	while (!flag.load() && std::chrono::steady_clock::now() < deadline)
	{
		std::this_thread::sleep_for(5ms);
	}
}

std::string Attempts(const nntp::ArticleResult& result)
{
	std::string text;
	for (const nntp::ServerAttempt& attempt : result.attempts)
	{
		text += std::to_string(attempt.serverId) + (attempt.success ? "+ " : "- ");
	}
	return text;
}

} // namespace

// A session that fails before the article starts says nothing about the article: with a single retry it must still
// arrive over the next session.
BOOST_FIXTURE_TEST_CASE(NntpComponent_ServerFaultBeforeReplyIsNotChargedToTheArticle, DownloadFixture)
{
	for (const Reply& fault : {Reply{"", true}, Reply{"400 idle too long\r\n"}, Reply{"480 authentication required\r\n"}})
	{
		ScriptedServer server([&fault](int session, std::string_view) { return session == 0 ? fault : Article(); });

		const auto results = Download({Plain(1, server.Port())}, {Job(1, "a@x")});

		BOOST_TEST_CONTEXT("fault: " << fault.data)
		{
			BOOST_REQUIRE_EQUAL(results.size(), 1U);
			BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::Ok);
			BOOST_CHECK_EQUAL(Attempts(results[0]), "1+ ");
		}
	}
}

// One article always makes the main server drop the connection. It comes from the backup, the others from the main
// server, and the failed attempt is counted.
BOOST_FIXTURE_TEST_CASE(NntpComponent_ArticleThatAlwaysDropsTheSessionGoesToTheBackup, DownloadFixture)
{
	ScriptedServer primary([](int, std::string_view command)
		{ return command.find("bad@x") != std::string_view::npos ? Reply{"", true} : ArticleFor(command); });
	ScriptedServer backup([](int, std::string_view command) { return ArticleFor(command); });

	const auto results = Download({Plain(1, primary.Port()), Plain(2, backup.Port(), 1)},
								  {Job(1, "<bad@x>"), Job(1, "<good@x>")});

	BOOST_REQUIRE_EQUAL(results.size(), 2U);
	for (const nntp::ArticleResult& result : results)
	{
		BOOST_CHECK(result.report.outcome == nntp::ArticleOutcome::Ok);
		BOOST_CHECK_EQUAL(Attempts(result), result.messageId.find("bad@x") != std::string::npos ? "1- 2+ " : "1+ ");
	}
}

// Without a backup the article fails instead of being requested forever.
BOOST_FIXTURE_TEST_CASE(NntpComponent_ArticleThatAlwaysDropsTheOnlySessionFails, DownloadFixture)
{
	ScriptedServer server([](int, std::string_view) { return Reply{"", true}; });

	const auto results = Download({Plain(1, server.Port())}, {Job(1, "bad@x")});

	BOOST_REQUIRE_EQUAL(results.size(), 1U);
	BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::Failed);
	BOOST_CHECK_EQUAL(Attempts(results[0]), "1- ");
}

// The only server is logged in but does not serve anything: it answers with a request for credentials or ends the
// service. That says nothing about the article, so it waits until the server works again.
BOOST_FIXTURE_TEST_CASE(NntpComponent_ServerThatDoesNotServeKeepsTheArticleWaiting, DownloadFixture)
{
	for (const char* refusal : {"400 service discontinued\r\n", "480 authentication required\r\n"})
	{
		ScriptedServer server([refusal](int session, std::string_view)
			{ return session < 2 * nntp::MAX_SESSION_DROPS ? Reply{refusal} : Article(); });

		const auto results = Download({Plain(1, server.Port())}, {Job(1, "a@x")});

		BOOST_TEST_CONTEXT("refusal: " << refusal)
		{
			BOOST_REQUIRE_EQUAL(results.size(), 1U);
			BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::Ok);
			BOOST_CHECK_EQUAL(Attempts(results[0]), "1+ ");
		}
	}
}

BOOST_FIXTURE_TEST_CASE(NntpComponent_DropInsideTheArticleIsStillCharged, DownloadFixture)
{
	ScriptedServer server([](int session, std::string_view)
		{ return session == 0 ? Reply{Article().data.substr(0, 60), true} : Article(); });

	const auto results = Download({Plain(1, server.Port())}, {Job(1, "a@x")});

	BOOST_REQUIRE_EQUAL(results.size(), 1U);
	BOOST_CHECK(results[0].report.outcome != nntp::ArticleOutcome::Ok);
	BOOST_CHECK_EQUAL(Attempts(results[0]), "1- ");
}

BOOST_FIXTURE_TEST_CASE(NntpComponent_ResultListsEveryServerThatAnswered, DownloadFixture)
{
	ScriptedServer primary([](int, std::string_view) { return Reply{"430 no such article\r\n"}; });
	ScriptedServer backup([](int, std::string_view) { return Article(); });

	const auto results = Download({Plain(1, primary.Port()), Plain(2, backup.Port(), 1)}, {Job(1, "a@x")});

	BOOST_REQUIRE_EQUAL(results.size(), 1U);
	BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::Ok);
	BOOST_CHECK_EQUAL(Attempts(results[0]), "1- 2+ ");
}

// Volumes and quotas count what arrived, not what was decoded from the final attempt.
BOOST_FIXTURE_TEST_CASE(NntpComponent_CountsEveryByteReceived, DownloadFixture)
{
	const std::string refusal = "400 busy\r\n";
	const std::string closing = "205 closing\r\n";
	ScriptedServer server(
		[&refusal, &closing](int session, std::string_view command)
		{
			if (command == "QUIT")
			{
				return Reply{closing};
			}
			return session == 0 ? Reply{refusal} : Article();
		});

	const auto results = Download({Plain(1, server.Port())}, {Job(1, "a@x")});

	const size_t greetings = 2 * std::string_view("200 ready\r\n").size();
	BOOST_REQUIRE_EQUAL(results.size(), 1U);
	BOOST_CHECK_EQUAL(received.load(), greetings + refusal.size() + Article().data.size() + closing.size());
}

// The server speed test sends its articles to one server: when it cannot be reached they fail, not wait.
BOOST_FIXTURE_TEST_CASE(NntpComponent_UnreachableDesiredServerFailsItsArticles, DownloadFixture)
{
	nntp::ArticleJob first = Job(1, "a@x");
	nntp::ArticleJob second = Job(1, "b@x");
	first.desiredServerId = second.desiredServerId = 1;

	// Both are submitted before the server is dialed. Otherwise the dial can fail between the two on a busy computer, and
	// the second one waits for the next attempt.
	const auto results = Download({Plain(1, 1)}, {first, second}, 60,
								  [](nntp::NntpComponent& downloader) { downloader.SetPaused(false, false); }, true);

	BOOST_REQUIRE_EQUAL(results.size(), 2U);
	BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::Failed);
	BOOST_CHECK(results[1].report.outcome == nntp::ArticleOutcome::Failed);
}

// A refused login is no verdict on the article: it goes back to the owner uncharged, to wait for the server.
BOOST_FIXTURE_TEST_CASE(NntpComponent_RefusedLoginReturnsDesiredArticleUncharged, DownloadFixture)
{
	ScriptedServer server([](int, std::string_view command)
		{
			if (command.starts_with("AUTHINFO USER"))
			{
				return Reply{"481 authentication failed\r\n"};
			}
			return Article();
		});
	nntp::ServerConfig config = Plain(1, server.Port());
	config.connect.username = "user";
	config.connect.password = "wrong";
	nntp::ArticleJob job = Job(1, "a@x");
	job.desiredServerId = 1;

	const auto results = Download({config}, {job}, 60);

	BOOST_REQUIRE_EQUAL(results.size(), 1U);
	BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::Canceled);
}

// The refused server is paced, so its desired-server work waits; a server that is not refusing is never paced.
BOOST_FIXTURE_TEST_CASE(NntpComponent_RefusedLoginPacesServerForItsDesiredWork, DownloadFixture)
{
	ScriptedServer server([](int, std::string_view command)
		{
			if (command.starts_with("AUTHINFO USER"))
			{
				return Reply{"481 authentication failed\r\n"};
			}
			return Article();
		});
	nntp::ServerConfig config = Plain(1, server.Port());
	config.connect.username = "user";
	config.connect.password = "wrong";
	nntp::ArticleJob job = Job(1, "a@x");
	job.desiredServerId = 1;

	nntp::NntpComponentConfig componentConfig;
	componentConfig.submitCapacity = 1;
	componentConfig.sinkFactory = NullSinks();
	componentConfig.articleRetries = 1;
	componentConfig.retryInterval = 60;
	componentConfig.servers = {config};
	async::ExecutorPool downloadControl{1};
	nntp::NntpComponent downloader{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								   downloadControl.At(0), std::move(componentConfig)};
	BOOST_REQUIRE(downloader.Submit(std::move(job)));

	std::vector<nntp::ArticleResult> results;
	const auto deadline = std::chrono::steady_clock::now() + 5s;
	while (results.empty() && std::chrono::steady_clock::now() < deadline)
	{
		for (nntp::ArticleResult& result : downloader.Completions().Drain())
		{
			results.push_back(std::move(result));
		}
		std::this_thread::sleep_for(5ms);
	}

	BOOST_REQUIRE_EQUAL(results.size(), 1U);
	BOOST_CHECK(!downloader.ServerMayDial(1));
	downloader.Stop();
}

// A file cancel is the owner's decision: the article keeps its retries and no server is recorded as tried.
BOOST_FIXTURE_TEST_CASE(NntpComponent_FileCancelIsNotChargedToTheArticle, DownloadFixture)
{
	std::atomic<bool> requested{false};
	ScriptedServer server([&requested](int, std::string_view command)
		{
			if (command.starts_with("BODY"))
			{
				requested = true;
			}
			// Never answers: the article stays in flight until it is cancelled.
			return Reply{};
		});

	const auto results = Download({Plain(1, server.Port())}, {Job(1, "a@x")}, 0,
								  [&requested](nntp::NntpComponent& downloader)
								  {
									  WaitFor(requested);
									  downloader.CancelFile(1);
								  });

	BOOST_REQUIRE_EQUAL(results.size(), 1U);
	BOOST_CHECK(results[0].report.IsCanceled());
	BOOST_CHECK(results[0].triedServers.empty());
	BOOST_CHECK_EQUAL(Attempts(results[0]), "");
}

// A server that reaches its quota gives its in-flight article back uncharged, and the next server serves it.
BOOST_FIXTURE_TEST_CASE(NntpComponent_QuotaCancelRequeuesWithoutCharge, DownloadFixture)
{
	std::atomic<bool> requested{false};
	ScriptedServer primary([&requested](int, std::string_view command)
		{
			if (command.starts_with("BODY"))
			{
				requested = true;
			}
			return Reply{};
		});
	ScriptedServer backup([](int, std::string_view) { return Article(); });

	nntp::ServerConfig exhausted = Plain(1, primary.Port());
	exhausted.view.quotaBlocked = true;
	exhausted.maxConnections = 0;

	const auto results = Download({Plain(1, primary.Port()), Plain(2, backup.Port(), 1)}, {Job(1, "a@x")}, 0,
								  [&](nntp::NntpComponent& downloader)
								  {
									  WaitFor(requested);
									  downloader.SetServers({exhausted, Plain(2, backup.Port(), 1)});
								  });

	BOOST_REQUIRE_EQUAL(results.size(), 1U);
	BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::Ok);
	BOOST_CHECK_EQUAL(Attempts(results[0]), "2+ ");
	BOOST_CHECK(results[0].triedServers.empty());
}

// A paused queue does not dispatch: the article waits, is not failed, and is served after the resume.
BOOST_FIXTURE_TEST_CASE(NntpComponent_PauseHoldsArticleUntilResume, DownloadFixture)
{
	std::atomic<bool> requested{false};
	ScriptedServer server([&requested](int, std::string_view command)
		{
			if (command.starts_with("BODY"))
			{
				requested = true;
			}
			return Article();
		});

	const auto results = Download({Plain(1, server.Port())}, {Job(1, "a@x")}, 0,
								  [&requested](nntp::NntpComponent& downloader)
								  {
									  std::this_thread::sleep_for(200ms);
									  BOOST_CHECK(!requested.load());
									  downloader.SetPaused(false, false);
								  },
								  true);

	BOOST_REQUIRE_EQUAL(results.size(), 1U);
	BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::Ok);
	BOOST_CHECK_EQUAL(Attempts(results[0]), "1+ ");
}

BOOST_AUTO_TEST_SUITE_END()
