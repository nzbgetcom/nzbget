
#include "nzbget.h"

#include <boost/test/unit_test.hpp>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "ArticleOutput.h"
#include "ArticleWriteSink.h"
#include "Async.h"
#include "DiskComponent.h"
#include "Log.h"
#include "ScriptServer.h"
#include "daemon/network/NetworkComponent.h"
#include "daemon/network/nntp/NntpComponent.h"

using namespace network;
using nntptest::ScriptServer;
using namespace std::chrono_literals;

// Reaches the queue and Requeue: a lease claims a job out of the queue and may return it after a cancel.
namespace network::nntp
{
class NntpComponentTest
{
public:
	// The lease claimed the file's first queued job, then CancelFile ran while the lease held it, then the lease
	// returns the job.
	static void RequeueAfterCancel(NntpComponent& component, int64_t fileId)
	{
		RequeueAfterCancelOf(component, fileId, fileId);
	}

	// As RequeueAfterCancel, but the cancel is for canceledFileId: the claimed job's own file is not canceled.
	static void RequeueAfterCancelOf(NntpComponent& component, int64_t claimedFileId, int64_t canceledFileId)
	{
		std::optional<Pending> claimed = Claim(component, claimedFileId);
		component.CancelFile(canceledFileId);
		if (claimed)
		{
			component.Requeue(std::move(*claimed));
		}
	}

	// Whether a refusal of pipelining is recorded for the server.
	static bool PipeliningRejected(NntpComponent& component, int serverId)
	{
		std::lock_guard<std::mutex> lock(component.m_mutex);
		return component.m_pipelining.IsRejected(serverId);
	}

	// One refused fetch of the server, and a fetch of it that got articles.
	static std::optional<PipelineMode> RefusePipelining(NntpComponent& component, int serverId)
	{
		return component.PipeliningRefused(serverId);
	}
	static void AcceptPipelining(NntpComponent& component, int serverId) { component.PipeliningAccepted(serverId); }

	// The depth a connection of the server gets at its next claim.
	static void FollowDepth(NntpComponent& component, int serverId, PipelineWindow& pipeline)
	{
		std::lock_guard<std::mutex> lock(component.m_mutex);
		component.FollowPipelineLocked(serverId, pipeline);
	}

	// Leases that hold an article and are serving it.
	static int ClaimedLeases(NntpComponent& component)
	{
		std::lock_guard<std::mutex> lock(component.m_mutex);
		return static_cast<int>(std::ranges::count_if(
			component.m_running.Entries(), [](const auto& entry) { return entry.second.kind == LeaseKind::Article; }));
	}

	// The lease claimed the file's first queued job and returns it, with no cancel in between.
	static void RequeueWithoutCancel(NntpComponent& component, int64_t fileId)
	{
		std::optional<Pending> claimed = Claim(component, fileId);
		if (claimed)
		{
			component.Requeue(std::move(*claimed));
		}
	}

private:
	static std::optional<Pending> Claim(NntpComponent& component, int64_t fileId)
	{
		std::lock_guard<std::mutex> lock(component.m_mutex);
		return component.m_queue.TakeFirst([fileId](const Pending& pending) { return pending.job.fileId == fileId; });
	}
};
} // namespace network::nntp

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
	return nntp::ArticleJob{fileId, messageId, "alt.binaries.test"};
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

// Counts the articles that reached Begin, i.e. passed the foreign-article gate.
class CountingSink final : public nntp::ArticleSink
{
public:
	explicit CountingSink(std::shared_ptr<std::atomic<int>> begins) : m_begins(std::move(begins)) {}
	Awaitable<Result<void>> Begin(const nntp::ArticleMeta&, int64_t) override
	{
		++*m_begins;
		co_return Result<void>{};
	}
	Awaitable<Result<void>> Write(std::span<const char>) override { co_return Result<void>{}; }
	Awaitable<void> Close(bool) override { co_return; }

	Awaitable<Result<void>> End(const nntp::ArticleMeta&) override { co_return Result<void>{}; }

private:
	std::shared_ptr<std::atomic<int>> m_begins;
};

// Polls a condition for up to three seconds; the caller checks the result.
template <typename Condition> void WaitUntil(Condition condition)
{
	for (int i = 0; i < 300 && !condition(); ++i)
	{
		std::this_thread::sleep_for(10ms);
	}
}

// Polls the completions until count results arrived or about 5 seconds passed.
std::vector<nntp::ArticleResult> WaitForResults(nntp::NntpComponent& component, size_t count,
												std::chrono::milliseconds limit = 5s)
{
	std::vector<nntp::ArticleResult> results;
	const auto until = std::chrono::steady_clock::now() + limit;
	while (results.size() < count && std::chrono::steady_clock::now() < until)
	{
		auto batch = component.Completions().Drain();
		results.insert(results.end(), batch.begin(), batch.end());
		if (results.size() < count)
		{
			std::this_thread::sleep_for(10ms);
		}
	}
	return results;
}

// Returns once every task queued on the control executor before this call has run.
void DrainControl(async::ExecutorPool& control)
{
	std::promise<void> done;
	std::future<void> finished = done.get_future();
	boost::asio::post(control.At(0), [&done] { done.set_value(); });
	finished.wait();
}

} // namespace

// A job that a lease returns after its file was canceled must not go back to the queue: it would be served ahead of
// the file's new leader. It is reported Canceled instead.
BOOST_FIXTURE_TEST_CASE(NntpComponent_RequeueAfterCancelIsReportedCanceled, NntpFixture)
{
	BOOST_CHECK(component.Submit(Job(7, "a@x")));

	network::nntp::NntpComponentTest::RequeueAfterCancel(component, 7);

	BOOST_CHECK_EQUAL(component.Capacity(), 2U);
	auto results = component.Completions().Drain();
	BOOST_REQUIRE_EQUAL(results.size(), 1U);
	BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::Canceled);
}

// The cancel covers the jobs submitted before it: a job submitted after the file was canceled queues as usual, and so
// does the same job when a lease returns it.
BOOST_FIXTURE_TEST_CASE(NntpComponent_SubmitAfterCancelQueuesNormally, NntpFixture)
{
	BOOST_CHECK(component.Submit(Job(7, "a@x")));
	network::nntp::NntpComponentTest::RequeueAfterCancel(component, 7);
	BOOST_REQUIRE(component.Submit(Job(7, "b@x")));
	network::nntp::NntpComponentTest::RequeueWithoutCancel(component, 7);

	BOOST_CHECK_EQUAL(component.Capacity(), 1U);
	auto results = component.Completions().Drain();
	BOOST_REQUIRE_EQUAL(results.size(), 1U);
	BOOST_CHECK_EQUAL(results[0].messageId, "a@x");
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

// A cancel of one file does not hold back a returned job of another file.
BOOST_FIXTURE_TEST_CASE(NntpComponent_CancelOfOtherFileKeepsReturnedJobQueued, NntpFixture)
{
	BOOST_CHECK(component.Submit(Job(7, "a@x")));
	network::nntp::NntpComponentTest::RequeueAfterCancelOf(component, 7, 8);

	BOOST_CHECK_EQUAL(component.Capacity(), 1U);
	BOOST_CHECK(component.Completions().Drain().empty());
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

// Two leases hold the first jobs of files 1 and 2; one CancelFiles signals both and leaves file 3's job alone.
BOOST_FIXTURE_TEST_CASE(NntpComponent_CancelFilesSignalsRunningLeasesOfEveryListedFile, NntpFixture)
{
	ScriptServer silent({{"200 ready\r\n"}, {"200 ready\r\n"}}); // never answers the group command
	silent.AllowSessions(2);
	nntp::NntpComponentConfig config;
	config.submitCapacity = 3;
	config.servers = {Server(1, silent.Port())};
	config.servers[0].maxConnections = 2;
	config.sinkFactory = NullSinks();
	async::ExecutorPool control{1};
	nntp::NntpComponent wide{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
							 control.At(0), std::move(config)};
	BOOST_REQUIRE(wide.Submit(Job(1, "a@x")));
	BOOST_REQUIRE(wide.Submit(Job(2, "b@x")));
	BOOST_REQUIRE(wide.Submit(Job(3, "c@x")));
	WaitUntil([&wide] { return network::nntp::NntpComponentTest::ClaimedLeases(wide) == 2; });
	BOOST_REQUIRE_EQUAL(network::nntp::NntpComponentTest::ClaimedLeases(wide), 2);

	const std::vector<int64_t> files = {1, 2};
	wide.CancelFiles(files);

	auto results = WaitForResults(wide, 2);
	BOOST_REQUIRE_EQUAL(results.size(), 2U);
	std::set<std::string> canceled;
	for (const auto& result : results)
	{
		BOOST_CHECK(result.report.outcome == nntp::ArticleOutcome::Canceled);
		canceled.insert(result.messageId);
	}
	BOOST_CHECK(canceled == (std::set<std::string>{"a@x", "b@x"}));
	std::this_thread::sleep_for(100ms);
	BOOST_CHECK(wide.Completions().Drain().empty()); // file 3 is not canceled
	wide.Stop();
}

// A cancel that frees a running lease closes the server's parked session, so the next article dials a new one instead
// of waiting for the provider's connection limit.
BOOST_FIXTURE_TEST_CASE(NntpComponent_CancelClosesParkedSessionWhenLeaseFreed, NntpFixture)
{
	const std::vector<std::string> missing = {"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n",
											  "430 no such article\r\n"};
	// Session 0 never answers the group command. Session 1 has a reply for the parked article too, so the server
	// keeps it open until the client reuses or closes it.
	const std::vector<std::string> parked = {"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n",
											 "430 no such article\r\n", "430 no such article\r\n"};
	ScriptServer server(std::initializer_list<std::vector<std::string>>{{"200 ready\r\n"}, parked, missing});
	server.AllowSessions(3);
	nntp::NntpComponentConfig config;
	config.submitCapacity = 3;
	config.servers = {Server(1, server.Port())};
	config.servers[0].maxConnections = 2;
	config.sinkFactory = NullSinks();
	config.idleHold = 1h;
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	BOOST_REQUIRE(component.Submit(Job(1, "a@x")));
	WaitUntil([&component] { return network::nntp::NntpComponentTest::ClaimedLeases(component) == 1; });
	BOOST_REQUIRE(component.Submit(Job(2, "b@x")));
	BOOST_REQUIRE_EQUAL(WaitForResults(component, 1).size(), 1U);
	// The result is published before the lease parks its session: wait until the lease has ended.
	WaitUntil([&component] { return network::nntp::NntpComponentTest::ClaimedLeases(component) == 1; });

	component.CancelFile(1);
	BOOST_REQUIRE(component.Submit(Job(2, "c@x")));
	auto results = WaitForResults(component, 2);
	component.Stop();

	BOOST_REQUIRE_EQUAL(results.size(), 2U);
	BOOST_CHECK_EQUAL(server.Accepts(), 3);
}

// A cancel that frees no lease leaves the parked session alone: the next article reuses it.
BOOST_FIXTURE_TEST_CASE(NntpComponent_CancelOfNothingKeepsParkedSession, NntpFixture)
{
	const std::vector<std::string> session = {"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n",
											  "430 no such article\r\n", "430 no such article\r\n"};
	ScriptServer server(session);
	nntp::NntpComponentConfig config;
	config.submitCapacity = 2;
	config.servers = {Server(1, server.Port())};
	config.sinkFactory = NullSinks();
	config.idleHold = 1h;
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	BOOST_REQUIRE(component.Submit(Job(7, "a@x")));
	BOOST_REQUIRE_EQUAL(WaitForResults(component, 1).size(), 1U);
	WaitUntil([&component] { return network::nntp::NntpComponentTest::ClaimedLeases(component) == 0; });
	component.CancelFile(9);
	BOOST_REQUIRE(component.Submit(Job(7, "b@x")));
	BOOST_REQUIRE_EQUAL(WaitForResults(component, 1).size(), 1U);
	component.Stop();

	BOOST_CHECK_EQUAL(server.Accepts(), 1);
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

BOOST_FIXTURE_TEST_CASE(NntpComponent_ArticleMissingOnEveryServerReportsNotFound, NntpFixture)
{
	const std::vector<std::string> missing = {"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n",
											  "430 no such article\r\n"};
	ScriptServer first(missing);
	ScriptServer second(missing);
	nntp::NntpComponentConfig config;
	config.submitCapacity = 2;
	config.servers = {Server(1, first.Port()), Server(2, second.Port())};
	config.sinkFactory = NullSinks();
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	BOOST_REQUIRE(component.Submit(Job(7, "a@x")));
	auto results = WaitForResults(component, 1);
	component.Stop();

	BOOST_REQUIRE_EQUAL(results.size(), 1U);
	BOOST_CHECK_EQUAL(results[0].fileId, 7);
	BOOST_CHECK_EQUAL(results[0].messageId, "a@x");
	BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::NotFound);
}

// Two articles on two connections: each is answered once. A lease that claims an article another lease already took
// must not answer it again, and no extra session is dialed for the two articles.
BOOST_FIXTURE_TEST_CASE(NntpComponent_EachArticleIsAnsweredOnceOnTwoConnections, NntpFixture)
{
	const std::vector<std::string> session = {"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n",
											  "430 no such article\r\n", "430 no such article\r\n"};
	ScriptServer server(std::initializer_list<std::vector<std::string>>{session, session});
	nntp::NntpComponentConfig config;
	config.submitCapacity = 2;
	nntp::ServerConfig serverConfig = Server(1, server.Port());
	serverConfig.maxConnections = 2;
	config.servers = {serverConfig};
	config.sinkFactory = NullSinks();
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	BOOST_REQUIRE(component.Submit(Job(7, "a@x")));
	BOOST_REQUIRE(component.Submit(Job(7, "b@x")));
	auto results = WaitForResults(component, 2);
	std::this_thread::sleep_for(100ms);
	auto extra = component.Completions().Drain();
	component.Stop();

	BOOST_REQUIRE_EQUAL(results.size(), 2U);
	BOOST_CHECK(extra.empty());
	BOOST_CHECK_NE(results[0].messageId, results[1].messageId);
	BOOST_CHECK_LE(server.Accepts(), 2);
}

// A connection that finished one article is kept idle: the next article is claimed on it, without a new session.
BOOST_FIXTURE_TEST_CASE(NntpComponent_SecondArticleReusesIdleConnection, NntpFixture)
{
	const std::vector<std::string> session = {"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n",
											  "430 no such article\r\n", "430 no such article\r\n"};
	ScriptServer server(session);
	nntp::NntpComponentConfig config;
	config.submitCapacity = 2;
	config.servers = {Server(1, server.Port())};
	config.sinkFactory = NullSinks();
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	BOOST_REQUIRE(component.Submit(Job(7, "a@x")));
	auto first = WaitForResults(component, 1);
	BOOST_REQUIRE(component.Submit(Job(7, "b@x")));
	auto second = WaitForResults(component, 1);
	component.Stop();

	BOOST_REQUIRE_EQUAL(first.size(), 1U);
	BOOST_REQUIRE_EQUAL(second.size(), 1U);
	BOOST_CHECK_EQUAL(second[0].messageId, "b@x");
	BOOST_CHECK_EQUAL(server.Accepts(), 1);
}

// Sessions the client never dials must not hold the server's destructor: it wakes accept() itself.
BOOST_AUTO_TEST_CASE(ScriptServer_DestructorReturnsWhenNoClientDialed)
{
	ScriptServer server(std::initializer_list<std::vector<std::string>>{{"200 ready\r\n"}, {"200 ready\r\n"}});
	BOOST_CHECK_EQUAL(server.Accepts(), 0);
}

// One connection serves both articles. The second one must start when the first one finishes,
// not when the 100 ms retry timer fires.
BOOST_FIXTURE_TEST_CASE(NntpComponent_QueuedArticleStartsWhenConnectionFrees, NntpFixture)
{
	const std::vector<std::string> missing = {"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n",
											  "430 no such article\r\n", "430 no such article\r\n"};
	ScriptServer server(missing);
	nntp::NntpComponentConfig config;
	config.submitCapacity = 2;
	config.servers = {Server(1, server.Port())};
	config.sinkFactory = NullSinks();
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	const auto start = std::chrono::steady_clock::now();
	BOOST_REQUIRE(component.Submit(Job(7, "a@x")));
	BOOST_REQUIRE(component.Submit(Job(7, "b@x")));
	auto results = WaitForResults(component, 2);
	const auto elapsed = std::chrono::steady_clock::now() - start;
	component.Stop();

	BOOST_REQUIRE_EQUAL(results.size(), 2U);
	BOOST_CHECK_LT(elapsed, 100ms);
}

// Stop() must not wait for the idle timer's full delay: the timer is cancelled and its handler releases its ticket.
BOOST_FIXTURE_TEST_CASE(NntpComponent_StopCancelsArmedIdleTimer, NntpFixture)
{
	const std::vector<std::string> missing = {"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n",
											  "430 no such article\r\n"};
	ScriptServer server(missing);
	nntp::NntpComponentConfig config;
	config.submitCapacity = 2;
	config.servers = {Server(1, server.Port())};
	config.sinkFactory = NullSinks();
	config.idleHold = 10s;
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	BOOST_REQUIRE(component.Submit(Job(7, "a@x")));
	BOOST_REQUIRE_EQUAL(WaitForResults(component, 1).size(), 1U);

	const auto start = std::chrono::steady_clock::now();
	component.Stop();
	BOOST_CHECK_LT(std::chrono::steady_clock::now() - start, 5s);
}

// A connection unused for idleHold is closed by the client, so an idle server does not keep sessions open.
BOOST_FIXTURE_TEST_CASE(NntpComponent_IdleConnectionClosedAfterHold, NntpFixture)
{
	const std::vector<std::string> missing = {"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n",
											  "430 no such article\r\n"};
	ScriptServer server(missing);
	nntp::NntpComponentConfig config;
	config.submitCapacity = 2;
	config.servers = {Server(1, server.Port())};
	config.sinkFactory = NullSinks();
	config.idleHold = 100ms;
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	BOOST_REQUIRE(component.Submit(Job(7, "a@x")));
	auto results = WaitForResults(component, 1);
	BOOST_REQUIRE_EQUAL(results.size(), 1U);
	bool closed = false;
	for (int i = 0; i < 300 && !closed; ++i)
	{
		closed = server.ClientClosed();
		if (!closed)
		{
			std::this_thread::sleep_for(10ms);
		}
	}
	component.Stop();

	BOOST_CHECK(closed);
}

// An idle connection is said goodbye to before the sweep closes it, so the server frees its session at once.
BOOST_FIXTURE_TEST_CASE(NntpComponent_IdleConnectionQuitBeforeClose, NntpFixture)
{
	const std::vector<std::string> missing = {"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n",
											  "430 no such article\r\n"};
	ScriptServer server(missing);
	nntp::NntpComponentConfig config;
	config.submitCapacity = 2;
	config.servers = {Server(1, server.Port())};
	config.sinkFactory = NullSinks();
	config.idleHold = 100ms;
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	BOOST_REQUIRE(component.Submit(Job(7, "a@x")));
	auto results = WaitForResults(component, 1);
	BOOST_REQUIRE_EQUAL(results.size(), 1U);
	bool closed = false;
	for (int i = 0; i < 300 && !closed; ++i)
	{
		closed = server.ClientClosed();
		if (!closed)
		{
			std::this_thread::sleep_for(10ms);
		}
	}
	// The server reads the close only after the QUIT, so the count is final here.
	const int commands = server.Commands();
	component.Stop();

	BOOST_CHECK(closed);
	// GROUP, BODY, then QUIT.
	BOOST_CHECK_EQUAL(commands, 3);
}

// A connection reused before idleHold expires stays open: the second article needs no new session.
BOOST_FIXTURE_TEST_CASE(NntpComponent_IdleConnectionReusedWithinHold, NntpFixture)
{
	const std::vector<std::string> missing = {"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n",
											  "430 no such article\r\n", "430 no such article\r\n"};
	ScriptServer server(missing);
	nntp::NntpComponentConfig config;
	config.submitCapacity = 2;
	config.servers = {Server(1, server.Port())};
	config.sinkFactory = NullSinks();
	config.idleHold = 5s;
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	BOOST_REQUIRE(component.Submit(Job(7, "a@x")));
	BOOST_REQUIRE_EQUAL(WaitForResults(component, 1).size(), 1U);
	BOOST_REQUIRE(component.Submit(Job(7, "b@x")));
	auto results = WaitForResults(component, 1);
	const bool closed = server.ClientClosed();
	component.Stop();

	BOOST_REQUIRE_EQUAL(results.size(), 1U);
	BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::NotFound);
	BOOST_CHECK(!closed);
}

// A reused session is probed with DATE first; a live one answers and keeps serving without a new dial.
BOOST_FIXTURE_TEST_CASE(NntpComponent_IdleSessionProbedBeforeReuseAndKeptWhenAlive, NntpFixture)
{
	const std::vector<std::string> script = {"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n",
											 "430 no such article\r\n", "111 20261210000000\r\n",
											 "430 no such article\r\n"};
	ScriptServer server(script);
	nntp::NntpComponentConfig config;
	config.submitCapacity = 2;
	config.servers = {Server(1, server.Port())};
	config.sinkFactory = NullSinks();
	config.idleProbeAfter = 0s;
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	BOOST_REQUIRE(component.Submit(Job(7, "a@x")));
	BOOST_REQUIRE_EQUAL(WaitForResults(component, 1).size(), 1U);
	BOOST_REQUIRE(component.Submit(Job(7, "b@x")));
	auto results = WaitForResults(component, 1);
	const int accepts = server.Accepts();
	const int commands = server.Commands();
	component.Stop();

	BOOST_REQUIRE_EQUAL(results.size(), 1U);
	BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::NotFound);
	BOOST_CHECK_EQUAL(accepts, 1);
	// GROUP and the first BODY, the DATE probe, then the second BODY: no second GROUP, the group is still selected.
	BOOST_CHECK_EQUAL(commands, 4);
}

// A reused session the server has closed fails its probe, so the lease dials a new one and the article is answered
// once, not charged with a retry for the lost session.
BOOST_FIXTURE_TEST_CASE(NntpComponent_ClosedIdleSessionRedialedWithoutChargingArticle, NntpFixture)
{
	const std::vector<std::string> session = {"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n",
											  "430 no such article\r\n"};
	ScriptServer server({session, session}, false, true);
	server.AllowSessions(2);
	nntp::NntpComponentConfig config;
	config.submitCapacity = 2;
	// One attempt: a charged retry would send the article to a second dial and show here as a second failure.
	config.articleRetries = 1;
	config.servers = {Server(1, server.Port())};
	config.sinkFactory = NullSinks();
	config.idleProbeAfter = 0s;
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	BOOST_REQUIRE(component.Submit(Job(7, "a@x")));
	BOOST_REQUIRE_EQUAL(WaitForResults(component, 1).size(), 1U);
	BOOST_REQUIRE(component.Submit(Job(7, "b@x")));
	auto results = WaitForResults(component, 1);
	const int accepts = server.Accepts();
	component.Stop();

	BOOST_REQUIRE_EQUAL(results.size(), 1U);
	BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::NotFound);
	BOOST_CHECK_EQUAL(accepts, 2);
}

// A reused session the server dropped before answering its first command is the session's loss, not the article's:
// without a probe the article is still not charged, and it goes to a new session.
BOOST_FIXTURE_TEST_CASE(NntpComponent_IdleLostOnReusedSessionIsNotCharged, NntpFixture)
{
	const std::vector<std::string> session = {"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n",
											  "430 no such article\r\n"};
	ScriptServer server({session, session}, false, true);
	server.AllowSessions(2);
	nntp::NntpComponentConfig config;
	config.submitCapacity = 2;
	// One attempt: a charged loss would fail the article here instead of sending it to a new session.
	config.articleRetries = 1;
	config.servers = {Server(1, server.Port())};
	config.sinkFactory = NullSinks();
	config.idleProbeAfter = std::chrono::hours{1};
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	BOOST_REQUIRE(component.Submit(Job(7, "a@x")));
	BOOST_REQUIRE_EQUAL(WaitForResults(component, 1).size(), 1U);
	BOOST_REQUIRE(component.Submit(Job(7, "b@x")));
	auto results = WaitForResults(component, 1);
	const int accepts = server.Accepts();
	component.Stop();

	BOOST_REQUIRE_EQUAL(results.size(), 1U);
	BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::NotFound);
	BOOST_CHECK_EQUAL(accepts, 2);
}

// The GROUP that is the reused session's first command is lost before its answer: that is an idle loss, the article
// is not charged, and the connection is dropped without dereferencing it.
BOOST_FIXTURE_TEST_CASE(NntpComponent_IdleLostOnGroupIsNotCharged, NntpFixture)
{
	const std::vector<std::string> session = {"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n",
											  "430 no such article\r\n"};
	ScriptServer server({session, session}, false, true);
	server.AllowSessions(2);
	nntp::NntpComponentConfig config;
	config.submitCapacity = 2;
	config.articleRetries = 1;
	config.servers = {Server(1, server.Port())};
	config.sinkFactory = NullSinks();
	config.idleProbeAfter = std::chrono::hours{1};
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	BOOST_REQUIRE(component.Submit(Job(7, "a@x")));
	BOOST_REQUIRE_EQUAL(WaitForResults(component, 1).size(), 1U);
	BOOST_REQUIRE(component.Submit(nntp::ArticleJob{7, "b@x", "alt.other"}));
	auto results = WaitForResults(component, 1);
	const int accepts = server.Accepts();
	component.Stop();

	BOOST_REQUIRE_EQUAL(results.size(), 1U);
	BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::NotFound);
	BOOST_CHECK_EQUAL(accepts, 2);
}

// GROUP is the session's first command here and it is answered: the BODY behind it that the server drops is a
// failure of the article, charged as usual, not an idle loss.
BOOST_FIXTURE_TEST_CASE(NntpComponent_LossAfterGroupAnswerIsCharged, NntpFixture)
{
	const std::vector<std::string> session = {"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n",
											  "430 no such article\r\n", "211 1 1 1 alt.other\r\n"};
	ScriptServer server({session, session}, false, true);
	server.AllowSessions(2);
	nntp::NntpComponentConfig config;
	config.submitCapacity = 2;
	config.articleRetries = 1;
	config.servers = {Server(1, server.Port())};
	config.sinkFactory = NullSinks();
	config.idleProbeAfter = std::chrono::hours{1};
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	BOOST_REQUIRE(component.Submit(Job(7, "a@x")));
	BOOST_REQUIRE_EQUAL(WaitForResults(component, 1).size(), 1U);
	BOOST_REQUIRE(component.Submit(nntp::ArticleJob{7, "b@x", "alt.other"}));
	auto results = WaitForResults(component, 1);
	const int accepts = server.Accepts();
	component.Stop();

	BOOST_REQUIRE_EQUAL(results.size(), 1U);
	// Charged: the article is not sent again on a new session, and its failure is not reported as not found.
	BOOST_CHECK(results[0].report.outcome != nntp::ArticleOutcome::NotFound);
	BOOST_CHECK_EQUAL(accepts, 1);
}

// A server that accepts the connection and never greets must end the dial within its budget, not within the
// article timeout (60 s here): the client closes the socket long before the timeout.
BOOST_FIXTURE_TEST_CASE(NntpComponent_SilentGreetingEndsWithinDialBudget, NntpFixture)
{
	ScriptServer server({""});
	auto serverConfig = Server(1, server.Port());
	serverConfig.connect.timeout = 60s;
	serverConfig.connect.dialTimeout = 200ms;
	nntp::NntpComponentConfig config;
	config.submitCapacity = 2;
	config.servers = {serverConfig};
	config.sinkFactory = NullSinks();
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	BOOST_REQUIRE(component.Submit(Job(7, "a@x")));
	bool closed = false;
	for (int i = 0; i < 300 && !closed; ++i)
	{
		closed = server.ClientClosed();
		if (!closed)
		{
			std::this_thread::sleep_for(10ms);
		}
	}
	component.Stop();
	BOOST_CHECK(closed);
}

// A connection that has not opened yet holds no article: while its dial is in flight the articles stay queued.
BOOST_FIXTURE_TEST_CASE(NntpComponent_DialInFlightHoldsNoArticles, NntpFixture)
{
	ScriptServer server({""});
	auto serverConfig = Server(1, server.Port());
	serverConfig.connect.timeout = 60s;
	serverConfig.connect.dialTimeout = 5s;
	nntp::NntpComponentConfig config;
	config.submitCapacity = 4;
	config.servers = {serverConfig};
	config.sinkFactory = NullSinks();
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	BOOST_REQUIRE(component.Submit(Job(7, "a1@x")));
	BOOST_REQUIRE(component.Submit(Job(7, "a2@x")));
	BOOST_REQUIRE(component.Submit(Job(7, "a3@x")));
	WaitUntil([&server] { return server.Accepted(); });
	BOOST_CHECK_EQUAL(component.Capacity(), 1u);
	component.Stop();
}

// A dial that times out leaves its articles queued and reports nothing for them.
BOOST_FIXTURE_TEST_CASE(NntpComponent_SilentDialLeavesArticlesQueued, NntpFixture)
{
	ScriptServer server({""});
	auto serverConfig = Server(1, server.Port());
	serverConfig.connect.timeout = 60s;
	serverConfig.connect.dialTimeout = 300ms;
	nntp::NntpComponentConfig config;
	config.submitCapacity = 4;
	config.servers = {serverConfig};
	config.sinkFactory = NullSinks();
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	BOOST_REQUIRE(component.Submit(Job(7, "b1@x")));
	BOOST_REQUIRE(component.Submit(Job(7, "b2@x")));
	bool closed = false;
	for (int i = 0; i < 300 && !closed; ++i)
	{
		closed = server.ClientClosed();
		std::this_thread::sleep_for(10ms);
	}
	BOOST_REQUIRE(closed);
	BOOST_CHECK_EQUAL(component.Capacity(), 2u);
	BOOST_CHECK(component.Completions().Drain().empty());
	component.Stop();
}

// CancelFile during a silent dial reaches the queued articles of the file: they are reported canceled, once each.
BOOST_FIXTURE_TEST_CASE(NntpComponent_CancelFileDuringSilentDialReportsQueuedArticles, NntpFixture)
{
	ScriptServer server({""});
	auto serverConfig = Server(1, server.Port());
	serverConfig.connect.timeout = 60s;
	serverConfig.connect.dialTimeout = 60s;
	nntp::NntpComponentConfig config;
	config.submitCapacity = 4;
	config.servers = {serverConfig};
	config.sinkFactory = NullSinks();
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	BOOST_REQUIRE(component.Submit(Job(7, "g1@x")));
	BOOST_REQUIRE(component.Submit(Job(7, "g2@x")));
	WaitUntil([&server] { return server.Accepted(); });
	component.CancelFile(7);
	auto results = WaitForResults(component, 2);
	component.Stop();
	BOOST_REQUIRE_EQUAL(results.size(), 2U);
	BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::Canceled);
	BOOST_CHECK(results[1].report.outcome == nntp::ArticleOutcome::Canceled);
	BOOST_CHECK(results[0].messageId != results[1].messageId);
}

// Each queued article gets exactly one result, and the server receives one BODY per article.
BOOST_FIXTURE_TEST_CASE(NntpComponent_EachQueuedArticleIsAnsweredOnce, NntpFixture)
{
	const std::vector<std::string> missing = {"200 ready\r\n",			 "211 1 1 1 alt.binaries.test\r\n",
											  "430 no such article\r\n", "430 no such article\r\n",
											  "430 no such article\r\n", "430 no such article\r\n"};
	ScriptServer server(missing);
	nntp::NntpComponentConfig config;
	config.submitCapacity = 4;
	config.servers = {Server(1, server.Port())};
	config.sinkFactory = NullSinks();
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	for (const char* messageId : {"c1@x", "c2@x", "c3@x", "c4@x"})
	{
		BOOST_REQUIRE(component.Submit(Job(7, messageId)));
	}
	auto results = WaitForResults(component, 4);
	std::this_thread::sleep_for(200ms);
	auto late = component.Completions().Drain();
	BOOST_CHECK_EQUAL(server.Commands(), 5); // GROUP and one BODY per article
	component.Stop();

	BOOST_REQUIRE_EQUAL(results.size(), 4U);
	BOOST_CHECK(late.empty());
	std::set<std::string> ids;
	for (const auto& result : results)
	{
		BOOST_CHECK(result.report.outcome == nntp::ArticleOutcome::NotFound);
		ids.insert(result.messageId);
	}
	BOOST_CHECK_EQUAL(ids.size(), 4U);
}

// Stop() ends the idle session with QUIT: the server reads it after the article and answers 205.
BOOST_FIXTURE_TEST_CASE(NntpComponent_StopSendsQuitToIdleSession, NntpFixture)
{
	ScriptServer server({"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n", "430 no such article\r\n",
						 "205 closing connection\r\n"});
	nntp::NntpComponentConfig config;
	config.submitCapacity = 1;
	config.servers = {Server(1, server.Port())};
	config.sinkFactory = NullSinks();
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	BOOST_REQUIRE(component.Submit(Job(7, "quit@x")));
	auto results = WaitForResults(component, 1);
	component.Stop();

	BOOST_REQUIRE_EQUAL(results.size(), 1U);
	BOOST_CHECK_EQUAL(server.Commands(), 3); // GROUP, BODY and QUIT
}

// A server that reads QUIT and never answers must not hold Stop(): the QUIT deadline ends the session.
BOOST_FIXTURE_TEST_CASE(NntpComponent_StopBoundsQuitWhenServerStaysSilent, NntpFixture)
{
	ScriptServer server({"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n", "430 no such article\r\n"});
	nntp::NntpComponentConfig config;
	config.submitCapacity = 1;
	config.servers = {Server(1, server.Port())};
	config.sinkFactory = NullSinks();
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	BOOST_REQUIRE(component.Submit(Job(7, "silent@x")));
	auto results = WaitForResults(component, 1);
	const auto started = std::chrono::steady_clock::now();
	component.Stop();
	const auto elapsed = std::chrono::steady_clock::now() - started;

	BOOST_REQUIRE_EQUAL(results.size(), 1U);
	BOOST_CHECK_EQUAL(server.Commands(), 3); // GROUP, BODY and the unanswered QUIT
	BOOST_CHECK(elapsed < 2s);
}

// Two jobs wait for a silent dial of server 1; a job any server can take is sent to server 2 meanwhile.
BOOST_FIXTURE_TEST_CASE(NntpComponent_QueuedJobServedWhileHeadWaitsForServer, NntpFixture)
{
	ScriptServer silent({""});
	auto silentConfig = Server(1, silent.Port());
	silentConfig.connect.timeout = 60s;
	silentConfig.connect.dialTimeout = 60s;
	ScriptServer working({"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n", "430 no such article\r\n"});
	nntp::NntpComponentConfig config;
	config.submitCapacity = 4;
	config.servers = {silentConfig, Server(2, working.Port())};
	config.sinkFactory = NullSinks();
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	for (const char* messageId : {"w1@x", "w2@x"})
	{
		nntp::ArticleJob job = Job(7, messageId);
		job.desiredServerId = 1;
		BOOST_REQUIRE(component.Submit(std::move(job)));
	}
	BOOST_REQUIRE(component.Submit(Job(7, "w3@x")));
	// GROUP and BODY reach server 2 while the two jobs ahead of w3 still wait for server 1.
	WaitUntil([&working] { return working.Commands() >= 2; });
	BOOST_CHECK_EQUAL(working.Commands(), 2);
	component.Stop();
}

// The text of the first logged message that starts with prefix, or empty when none does.
std::string LoggedWithPrefix(std::string_view prefix)
{
	auto messages = g_Log->GuardMessages();
	for (Message& message : *messages)
	{
		const std::string_view text(message.GetText());
		if (text.starts_with(prefix))
		{
			return std::string(text);
		}
	}
	return {};
}

// A refused dial logs the server's own answer, so the reason is the one the server gave.
BOOST_FIXTURE_TEST_CASE(NntpComponent_RefusedDialLogsServerReply, NntpFixture)
{
	g_Log->Clear();
	ScriptServer server({"400 service unavailable\r\n"});
	nntp::NntpComponentConfig config;
	config.submitCapacity = 4;
	config.retryInterval = 1;
	auto serverConfig = Server(1, server.Port());
	serverConfig.connect.name = "test-server";
	config.servers = {serverConfig};
	config.sinkFactory = NullSinks();
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	BOOST_REQUIRE(component.Submit(Job(7, "r1@x")));
	const std::string prefix = "Connection to test-server (127.0.0.1) failed:";
	WaitUntil([&prefix] { return !LoggedWithPrefix(prefix).empty(); });
	BOOST_CHECK_EQUAL(LoggedWithPrefix(prefix),
					  "Connection to test-server (127.0.0.1) failed: 400 service unavailable; retrying in up to 1 sec");
	component.Stop();
}

// A job that already failed on a server waits for the next level. Withdrawing its file takes it out as well: a waiting
// job must not count as the file's download, and it starts its retry levels over when it is submitted again.
BOOST_FIXTURE_TEST_CASE(NntpComponent_CancelFileTakesJobsThatAlreadyFailedOnAServer, NntpFixture)
{
	g_Log->Clear();
	const std::vector<std::string> missing = {"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n",
											  "430 no such article\r\n"};
	ScriptServer first(missing);
	ScriptServer refusing({"400 service unavailable\r\n"});
	nntp::NntpComponentConfig config;
	config.submitCapacity = 2;
	config.retryInterval = 60;
	auto levelOne = Server(2, refusing.Port());
	levelOne.view.level = 1;
	config.servers = {Server(1, first.Port()), levelOne};
	config.sinkFactory = NullSinks();
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	BOOST_REQUIRE(component.Submit(Job(7, "a@x")));
	WaitUntil([] { return !LoggedWithPrefix("Article a@x @ all level 0 servers failed").empty(); });
	// The job is back in the queue once the refused dial settles it; while it is still in a lease, Capacity() is 2.
	WaitUntil([&component] { return component.Capacity() == 1; });

	component.CancelFile(7);
	BOOST_CHECK_EQUAL(component.Capacity(), 2U);
	auto results = WaitForResults(component, 1);
	BOOST_REQUIRE_EQUAL(results.size(), 1U);
	BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::Canceled);
	// The server that failed the job is kept for its resubmission.
	const std::vector<int> failedOn = {1};
	BOOST_CHECK(results[0].triedServers == failedOn);
	component.Stop();
}

// A resubmitted job keeps the servers it failed on: it is not dialed there again.
BOOST_FIXTURE_TEST_CASE(NntpComponent_ResubmittedJobDoesNotReturnToServersItFailedOn, NntpFixture)
{
	ScriptServer first({"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n", "430 no such article\r\n"});
	ScriptServer refusing({"400 service unavailable\r\n"});
	nntp::NntpComponentConfig config;
	config.submitCapacity = 2;
	config.retryInterval = 60;
	auto levelOne = Server(2, refusing.Port());
	levelOne.view.level = 1;
	config.servers = {Server(1, first.Port()), levelOne};
	config.sinkFactory = NullSinks();
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	nntp::ArticleJob job = Job(7, "a@x");
	job.triedServers = {1};
	BOOST_REQUIRE(component.Submit(std::move(job)));
	WaitUntil([&refusing] { return refusing.Accepts() >= 1; });
	component.Stop();
	BOOST_CHECK_EQUAL(first.Accepts(), 0);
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

// Jobs that no server can take stay queued in place: Capacity() counts them and nothing is reported.
BOOST_FIXTURE_TEST_CASE(NntpComponent_WaitingJobsKeepTheirQueueSlots, NntpFixture)
{
	ScriptServer silent({""});
	auto serverConfig = Server(1, silent.Port());
	serverConfig.connect.timeout = 60s;
	serverConfig.connect.dialTimeout = 60s;
	nntp::NntpComponentConfig config;
	config.submitCapacity = 4;
	config.servers = {serverConfig, Server(2, 1)};
	config.servers[1].maxConnections = 0; // inactive: no server can take a job that wants it
	config.sinkFactory = NullSinks();
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	for (const char* messageId : {"k1@x", "k2@x", "k3@x"})
	{
		nntp::ArticleJob job = Job(7, messageId);
		job.desiredServerId = 1;
		BOOST_REQUIRE(component.Submit(std::move(job)));
	}
	WaitUntil([&silent] { return silent.Accepted(); });
	std::this_thread::sleep_for(100ms);
	BOOST_CHECK_EQUAL(component.Capacity(), 1U);
	BOOST_CHECK(component.Completions().Drain().empty());
	component.Stop();
}

// Stopping while a silent dial holds no article reports each queued article once, as canceled.
BOOST_FIXTURE_TEST_CASE(NntpComponent_StopDuringSilentDialReportsEachArticleOnce, NntpFixture)
{
	ScriptServer server({""});
	auto serverConfig = Server(1, server.Port());
	serverConfig.connect.timeout = 60s;
	serverConfig.connect.dialTimeout = 60s;
	nntp::NntpComponentConfig config;
	config.submitCapacity = 4;
	config.servers = {serverConfig};
	config.sinkFactory = NullSinks();
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	BOOST_REQUIRE(component.Submit(Job(7, "d1@x")));
	BOOST_REQUIRE(component.Submit(Job(7, "d2@x")));
	WaitUntil([&server] { return server.Accepted(); });
	component.Stop();
	auto results = component.Completions().Drain();
	BOOST_REQUIRE_EQUAL(results.size(), 2U);
	BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::Canceled);
	BOOST_CHECK(results[1].report.outcome == nntp::ArticleOutcome::Canceled);
	BOOST_CHECK(results[0].messageId != results[1].messageId);
}

// An optional server whose dial fails is passed over at once: the article is answered by the next level.
BOOST_FIXTURE_TEST_CASE(NntpComponent_OptionalLevelDialFailureEscalates, NntpFixture)
{
	ScriptServer silent({""});
	ScriptServer working({"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n", "430 no such article\r\n"});
	auto silentConfig = Server(1, silent.Port());
	silentConfig.view.optional = true;
	silentConfig.connect.timeout = 60s;
	silentConfig.connect.dialTimeout = 300ms;
	auto workingConfig = Server(2, working.Port());
	workingConfig.view.level = 1;
	nntp::NntpComponentConfig config;
	config.submitCapacity = 2;
	config.servers = {silentConfig, workingConfig};
	config.sinkFactory = NullSinks();
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	BOOST_REQUIRE(component.Submit(Job(7, "e1@x")));
	auto results = WaitForResults(component, 1);
	component.Stop();
	BOOST_REQUIRE_EQUAL(results.size(), 1U);
	BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::NotFound);
}

BOOST_FIXTURE_TEST_CASE(NntpComponent_PausedJobIsHeldUntilUnpaused, NntpFixture)
{
	const std::vector<std::string> missing = {"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n",
											  "430 no such article\r\n"};
	ScriptServer server(missing);
	nntp::NntpComponentConfig config;
	config.submitCapacity = 2;
	config.servers = {Server(1, server.Port())};
	config.sinkFactory = NullSinks();
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	component.SetPaused(true, false);
	BOOST_REQUIRE(component.Submit(Job(7, "a@x")));
	std::this_thread::sleep_for(std::chrono::milliseconds(300));
	BOOST_CHECK(component.Completions().Drain().empty());

	component.SetPaused(false, false);
	auto results = WaitForResults(component, 1);
	component.Stop();

	BOOST_REQUIRE_EQUAL(results.size(), 1U);
	BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::NotFound);
}

// A queued article of a held file is not dispatched, so it gets no result, until the hold is lifted.
BOOST_FIXTURE_TEST_CASE(NntpComponent_HeldFileArticleWaitsUnansweredUntilReleased, NntpFixture)
{
	const std::vector<std::string> missing = {"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n",
											  "430 no such article\r\n"};
	ScriptServer server(missing);
	nntp::NntpComponentConfig config;
	config.submitCapacity = 2;
	config.servers = {Server(1, server.Port())};
	config.sinkFactory = NullSinks();
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	component.SetAdmission(nntp::Admission{false, false, {7}});
	BOOST_REQUIRE(component.Submit(Job(7, "a@x")));
	std::this_thread::sleep_for(std::chrono::milliseconds(300));
	BOOST_CHECK(component.Completions().Drain().empty());

	component.SetAdmission(nntp::Admission{});
	auto results = WaitForResults(component, 1);
	component.Stop();

	BOOST_REQUIRE_EQUAL(results.size(), 1U);
	BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::NotFound);
}

// The probe of a held file is served while the file's other queued article keeps waiting for the release.
BOOST_FIXTURE_TEST_CASE(NntpComponent_ProbeOfHeldFileIsServedWhileOtherArticleWaits, NntpFixture)
{
	const std::vector<std::string> missing = {"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n",
											  "430 no such article\r\n"};
	ScriptServer server(missing);
	nntp::NntpComponentConfig config;
	config.submitCapacity = 2;
	config.servers = {Server(1, server.Port())};
	config.sinkFactory = NullSinks();
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	component.SetAdmission(nntp::Admission{false, false, {7}});
	BOOST_REQUIRE(component.Submit(Job(7, "plain@x")));
	nntp::ArticleJob probe = Job(7, "probe@x");
	probe.directRenameProbe = true;
	BOOST_REQUIRE(component.Submit(std::move(probe)));
	auto results = WaitForResults(component, 1);
	std::this_thread::sleep_for(300ms);
	BOOST_CHECK(component.Completions().Drain().empty());
	// GROUP and the probe's BODY only: the plain article of the held file was never requested
	BOOST_CHECK_EQUAL(server.Commands(), 2);
	component.Stop();

	BOOST_REQUIRE_EQUAL(results.size(), 1U);
	BOOST_CHECK_EQUAL(results[0].messageId, "probe@x");
	BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::NotFound);
}

BOOST_FIXTURE_TEST_CASE(NntpComponent_SetServersActivatesInactiveServer, NntpFixture)
{
	const std::vector<std::string> missing = {"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n",
											  "430 no such article\r\n"};
	ScriptServer server(missing);
	nntp::NntpComponentConfig config;
	config.submitCapacity = 2;
	config.servers = {Server(1, server.Port())};
	config.servers[0].maxConnections = 0; // inactive at startup
	config.sinkFactory = NullSinks();
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	BOOST_REQUIRE(component.Submit(Job(7, "a@x")));
	std::this_thread::sleep_for(std::chrono::milliseconds(200));
	BOOST_CHECK(component.Completions().Drain().empty());

	component.SetServers({Server(1, server.Port())});
	auto results = WaitForResults(component, 1);
	component.Stop();

	BOOST_REQUIRE_EQUAL(results.size(), 1U);
	BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::NotFound);
}

BOOST_FIXTURE_TEST_CASE(NntpComponent_CrcMismatchFailsOverAtOnceWithoutSameServerRetry, NntpFixture)
{
	// Server 1 has one article with a wrong CRC and no further replies: a same-server retry would hang.
	const std::string badCrc =
		"222 0 <a@x>\r\n=ybegin line=128 size=5 name=test.bin\r\nhello\r\n=yend size=5 crc32=00000001\r\n.\r\n";
	ScriptServer first({"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n", badCrc});
	ScriptServer second({"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n", "430 no such article\r\n"});
	nntp::NntpComponentConfig config;
	config.submitCapacity = 2;
	config.servers = {Server(1, first.Port()), Server(2, second.Port())};
	config.servers[1].view.level = 1; // reached only after server 1 failed, so the order is deterministic
	config.sinkFactory = NullSinks();
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	BOOST_REQUIRE(component.Submit(Job(7, "a@x")));
	auto results = WaitForResults(component, 1);
	component.Stop();

	BOOST_REQUIRE_EQUAL(results.size(), 1U);
	BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::NotFound);
	BOOST_CHECK_EQUAL(results[0].serverId, 2);
}

BOOST_FIXTURE_TEST_CASE(NntpComponent_StopUnderLoadReportsOneResultPerJob, NntpFixture)
{
	ScriptServer silent({"200 ready\r\n"}); // one connection, never answers: one job in flight, the rest wait for it
	nntp::NntpComponentConfig config;
	config.submitCapacity = 6;
	config.servers = {Server(1, silent.Port())};
	config.sinkFactory = NullSinks();
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	for (int i = 0; i < 6; ++i)
	{
		BOOST_REQUIRE(component.Submit(Job(7, ("m" + std::to_string(i) + "@x").c_str())));
	}
	std::this_thread::sleep_for(100ms);

	component.Stop();

	auto results = component.Completions().Drain();
	BOOST_REQUIRE_EQUAL(results.size(), 6U);
	std::set<std::string> ids;
	for (const auto& result : results)
	{
		BOOST_CHECK(result.report.outcome == nntp::ArticleOutcome::Canceled);
		ids.insert(result.messageId);
	}
	BOOST_CHECK_EQUAL(ids.size(), 6U);
}

BOOST_FIXTURE_TEST_CASE(NntpComponent_StopCancelsArticleWaitingForServer, NntpFixture)
{
	ScriptServer silent({"200 ready\r\n"}); // never answers the group command
	nntp::NntpComponentConfig config;
	config.submitCapacity = 2;
	config.servers = {Server(1, silent.Port())};
	config.sinkFactory = NullSinks();
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	BOOST_REQUIRE(component.Submit(Job(7, "a@x")));
	std::this_thread::sleep_for(100ms); // let the article reach the server

	component.Stop();

	auto results = component.Completions().Drain();
	BOOST_REQUIRE_EQUAL(results.size(), 1U);
	BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::Canceled);
}

BOOST_FIXTURE_TEST_CASE(NntpComponent_CancelFileCancelsRunningArticleOfThatFile, NntpFixture)
{
	ScriptServer silent({"200 ready\r\n"}); // never answers the group command
	nntp::NntpComponentConfig config;
	config.submitCapacity = 2;
	config.servers = {Server(1, silent.Port())};
	config.sinkFactory = NullSinks();
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	BOOST_REQUIRE(component.Submit(Job(7, "a@x")));
	std::this_thread::sleep_for(100ms); // let the article reach the server

	component.CancelFile(7);

	auto results = WaitForResults(component, 1);
	BOOST_REQUIRE_EQUAL(results.size(), 1U);
	BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::Canceled);
	component.Stop();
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

BOOST_FIXTURE_TEST_CASE(NntpComponent_MissingArticleCountsAsHealthy, NntpFixture)
{
	ScriptServer server({"200 ready\r\n", "430 no such article\r\n"});

	auto result = component.TestServer(Check(server.Port()));

	BOOST_CHECK(result.Ok());
}

BOOST_FIXTURE_TEST_CASE(NntpComponent_RejectedPasswordFails, NntpFixture)
{
	ScriptServer server({"200 ready\r\n", "381 password required\r\n", "481 bad login\r\n"});
	auto check = Check(server.Port());
	check.username = "user";
	check.password = "wrong";

	auto result = component.TestServer(check);

	BOOST_REQUIRE(!result.Ok());
	BOOST_CHECK(result.error == Error::NntpAuthRejected);
	BOOST_CHECK_EQUAL(result.Describe("test server", "127.0.0.1"),
					  "Authorization for test server (127.0.0.1) failed: 481 bad login");
}

BOOST_FIXTURE_TEST_CASE(NntpComponent_ClosedPortFails, NntpFixture)
{
	asio::io_context context;
	asio::ip::tcp::acceptor acceptor(context, {asio::ip::make_address("127.0.0.1"), 0});
	const uint16_t port = acceptor.local_endpoint().port();
	acceptor.close();

	auto result = component.TestServer(Check(port));

	BOOST_CHECK(!result.Ok());
}

BOOST_FIXTURE_TEST_CASE(NntpComponent_StopCancelsStalledCheck, NntpFixture)
{
	// The server never answers BODY, and the timeout is far longer than the test.
	ScriptServer server({"200 ready\r\n"});
	auto check = Check(server.Port());
	check.timeout = 30s;

	nntp::SessionOutcome result;
	std::thread caller([&] { result = component.TestServer(check); });
	std::this_thread::sleep_for(300ms);

	const auto started = std::chrono::steady_clock::now();
	component.Stop();
	const auto stopTime = std::chrono::steady_clock::now() - started;
	caller.join();

	BOOST_CHECK(stopTime < 5s);
	BOOST_CHECK(result.error != Error::None);
}

// The request runs on its own executor through an unbound co_spawn, as TlsContexts::Get does. It reports the
// moment it is entered, so the test stops the component while the request is still pending.
class SlowTlsProvider final : public TlsProvider
{
public:
	SlowTlsProvider(async::Executor executor, std::shared_ptr<std::promise<void>> entered)
		: m_executor(std::move(executor)), m_entered(std::move(entered))
	{
	}

	Awaitable<Result<std::shared_ptr<ssl::context>>> Get(CertVerification, std::string) override
	{
		co_return co_await asio::co_spawn(m_executor, Delayed(m_entered), asio::use_awaitable);
	}

private:
	static Awaitable<Result<std::shared_ptr<ssl::context>>> Delayed(std::shared_ptr<std::promise<void>> entered)
	{
		entered->set_value();
		asio::steady_timer delay(co_await asio::this_coro::executor);
		delay.expires_after(500ms);
		co_await delay.async_wait(asio::use_awaitable);
		co_return std::make_shared<ssl::context>(ssl::context::tls_client);
	}

	async::Executor m_executor;
	std::shared_ptr<std::promise<void>> m_entered;
};

BOOST_AUTO_TEST_CASE(NntpComponent_StopDuringPendingTlsRequestDoesNotWaitForHandshake)
{
	// The server accepts and never answers the handshake; the dial budget is long enough to show a wait.
	ScriptServer server(std::vector<std::string>{});
	async::ExecutorPool pool{1};
	async::ExecutorPool control{1};
	async::ExecutorPool tlsPool{1};
	auto entered = std::make_shared<std::promise<void>>();
	auto enteredSignal = entered->get_future();
	nntp::NntpComponent component{pool,
								  std::make_unique<nntp::DialConnectorFactory>(
									  std::make_shared<SlowTlsProvider>(tlsPool.Next(), entered)),
								  control.At(0), {.submitCapacity = 2}};
	nntp::ServerCheck check;
	check.host = "127.0.0.1";
	check.port = server.Port();
	check.tls = true;
	check.timeout = 30s;
	check.dialTimeout = 20s;

	nntp::SessionOutcome result;
	std::thread caller([&] { result = component.TestServer(check); });
	BOOST_REQUIRE(enteredSignal.wait_for(5s) == std::future_status::ready);

	const auto started = std::chrono::steady_clock::now();
	component.Stop();
	const auto stopTime = std::chrono::steady_clock::now() - started;
	caller.join();

	BOOST_CHECK(stopTime < 5s);
	BOOST_CHECK(result.error == Error::Canceled);
}

BOOST_FIXTURE_TEST_CASE(NntpComponent_ForeignArticleRejectedBeforeSink, NntpFixture)
{
	// The article declares 5000 bytes, the NZB says 100: the gate must reject it before any sink call.
	ScriptServer server({"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n",
						 "222 0 <a@x>\r\n=ybegin line=128 size=5000 name=test.bin\r\nabcd\r\n=yend size=4\r\n.\r\n"});
	auto begins = std::make_shared<std::atomic<int>>(0);
	nntp::NntpComponentConfig config;
	config.submitCapacity = 2;
	config.servers = {Server(1, server.Port())};
	config.articleRetries = 1;
	config.sinkFactory = [begins](const nntp::ArticleJob&) { return std::make_unique<CountingSink>(begins); };
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	auto job = Job(7, "a@x");
	job.encodedBytes = 100;
	job.token = 42;
	BOOST_REQUIRE(component.Submit(job));
	auto results = WaitForResults(component, 1);
	component.Stop();

	BOOST_REQUIRE_EQUAL(results.size(), 1U);
	BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::Failed);
	BOOST_CHECK_EQUAL(results[0].serverId, 1);
	BOOST_CHECK_EQUAL(results[0].token, 42U);
	BOOST_CHECK_EQUAL(begins->load(), 0);
}

// Counts how the attempt closed its sink. The result is published only after Close has run, so the count is
// already final when the result is seen.
struct CloseLog
{
	std::atomic<int> closes{0};
	std::atomic<int> successCloses{0};
	std::atomic<bool> throwOnWrite{false};
};

class ClosingSink final : public nntp::ArticleSink
{
public:
	explicit ClosingSink(std::shared_ptr<CloseLog> log) : m_log(std::move(log)) {}
	Awaitable<Result<void>> Begin(const nntp::ArticleMeta&, int64_t) override { co_return Result<void>{}; }
	Awaitable<Result<void>> Write(std::span<const char>) override
	{
		if (m_log->throwOnWrite)
		{
			throw std::runtime_error("sink failure");
		}
		co_return Result<void>{};
	}
	Awaitable<Result<void>> End(const nntp::ArticleMeta&) override { co_return Result<void>{}; }
	Awaitable<void> Close(bool success) override
	{
		++m_log->closes;
		if (success)
		{
			++m_log->successCloses;
		}
		co_return;
	}

private:
	std::shared_ptr<CloseLog> m_log;
};

BOOST_FIXTURE_TEST_CASE(NntpComponent_ClosesSinkBeforeSuccessfulResult, NntpFixture)
{
	// yEnc body "hello" (CRC 3610a686), encoded: the sink receives it and must be closed on success.
	ScriptServer server({"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n",
						 std::string("222 0 <a@x>\r\n=ybegin line=128 size=5 name=test.bin\r\n") +
							 "\x92\x8f\x96\x96\x99" + "\r\n=yend size=5 crc32=3610a686\r\n.\r\n"});
	auto log = std::make_shared<CloseLog>();
	nntp::NntpComponentConfig config;
	config.submitCapacity = 2;
	config.servers = {Server(1, server.Port())};
	config.articleRetries = 1;
	config.sinkFactory = [log](const nntp::ArticleJob&) { return std::make_unique<ClosingSink>(log); };
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	BOOST_REQUIRE(component.Submit(Job(7, "a@x")));
	auto results = WaitForResults(component, 1);
	component.Stop();

	BOOST_REQUIRE_EQUAL(results.size(), 1U);
	BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::Ok);
	BOOST_CHECK_EQUAL(log->closes.load(), 1);
	BOOST_CHECK_EQUAL(log->successCloses.load(), 1);
}

BOOST_FIXTURE_TEST_CASE(NntpComponent_ClosesSinkWithFailureWhenSinkThrows, NntpFixture)
{
	ScriptServer server({"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n",
						 std::string("222 0 <a@x>\r\n=ybegin line=128 size=5 name=test.bin\r\n") +
							 "\x92\x8f\x96\x96\x99" + "\r\n=yend size=5 crc32=3610a686\r\n.\r\n"});
	auto log = std::make_shared<CloseLog>();
	log->throwOnWrite = true;
	nntp::NntpComponentConfig config;
	config.submitCapacity = 2;
	config.servers = {Server(1, server.Port())};
	config.articleRetries = 1;
	config.sinkFactory = [log](const nntp::ArticleJob&) { return std::make_unique<ClosingSink>(log); };
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	BOOST_REQUIRE(component.Submit(Job(7, "a@x")));
	auto results = WaitForResults(component, 1);
	component.Stop();

	BOOST_REQUIRE_EQUAL(results.size(), 1U);
	// A sink exception is an article failure, not a cancel: a cancel would be requeued forever.
	BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::Failed);
	BOOST_CHECK(results[0].report.error == network::Error::LocalFailure);
	BOOST_CHECK_EQUAL(log->closes.load(), 1);
	BOOST_CHECK_EQUAL(log->successCloses.load(), 0);
}

BOOST_FIXTURE_TEST_CASE(NntpComponent_StoppedRejectsNewChecks, NntpFixture)
{
	component.Stop();
	component.Stop();

	auto result = component.TestServer(Check(1));

	BOOST_REQUIRE(!result.Ok());
	BOOST_CHECK(result.error == Error::Canceled);
}

namespace
{

// Records the lane's calls; the test reads them only after the completion, which follows the settlement.
class RecordingOutput final : public nntp::ArticleOutput
{
public:
	nntp::StartResult Start(const nntp::ArticleMeta&, int64_t) override
	{
		m_events.push_back("start");
		m_data.clear(); // a retried article starts from nothing, as the writer's temporary file does
		return nntp::StartResult::Started;
	}
	bool Write(std::span<const char> data) override
	{
		m_data.append(data.data(), data.size());
		return true;
	}
	bool Finish(bool success, uint32_t) override
	{
		m_events.push_back(success ? "finish:ok" : "finish:failed");
		return success;
	}

	std::vector<std::string> m_events;
	std::string m_data;
};

} // namespace

// M2 seam: an article travels network -> ArticleWriteSink -> DiskComponent, settles before its completion is published,
// and the components stop in the Runtime order (Nntp, then Disk) without losing the write.
BOOST_FIXTURE_TEST_CASE(NntpComponent_ArticleSettlesThroughDiskBeforeTeardown, NntpFixture)
{
	// "kkkkk" is five yEnc-encoded bytes ("AAAAA"): each byte is the plain byte plus 42.
	const std::vector<std::string> replies = {
		"200 ready\r\n",
		"211 1 1 1 alt.binaries.test\r\n",
		"222 0 <a@x>\r\n=ybegin line=128 size=5 name=a.bin\r\nkkkkk\r\n=yend size=5 crc32=19f85109\r\n.\r\n",
	};
	ScriptServer server(replies);
	async::ExecutorPool diskPool{1};
	disk::DiskComponent disk(diskPool, 4);
	auto output = std::make_shared<RecordingOutput>();

	nntp::NntpComponentConfig config;
	config.submitCapacity = 2;
	config.servers = {Server(1, server.Port())};
	config.sinkFactory = [&disk](const nntp::ArticleJob& job) { return MakeArticleWriteSink(disk, job); };
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	nntp::ArticleJob job = Job(7, "a@x");
	job.output = output;
	BOOST_REQUIRE(component.Submit(std::move(job)));
	auto results = WaitForResults(component, 1);
	component.Stop();
	disk.Stop();

	BOOST_REQUIRE_EQUAL(results.size(), 1U);
	BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::Ok);
	const std::vector<std::string> expectedEvents{"start", "finish:ok"};
	BOOST_CHECK(output->m_events == expectedEvents);
	BOOST_CHECK_EQUAL(output->m_data, "AAAAA");
}

// Waits until the script has consumed count commands; false when it did not within a few seconds.
bool WaitForCommands(const ScriptServer& server, int count)
{
	for (int i = 0; i < 500 && server.Commands() < count; ++i)
	{
		std::this_thread::sleep_for(10ms);
	}
	return server.Commands() >= count;
}

nntp::NntpComponentConfig PipelinedBatchConfig(const NntpFixture& fixture, uint16_t port, std::shared_ptr<CloseLog> log)
{
	auto serverConfig = fixture.Server(1, port);
	serverConfig.pipelining = nntp::PipelineMode::Pipelined;
	nntp::NntpComponentConfig config;
	config.submitCapacity = 4;
	config.servers = {serverConfig};
	config.articleRetries = 1;
	config.sinkFactory = [log](const nntp::ArticleJob&) { return std::make_unique<ClosingSink>(log); };
	return config;
}

// A pipelined batch spans two files of the same group: the connection keeps refilling its window with the next
// file's articles, so the server gets both BODY commands before answering either.
BOOST_FIXTURE_TEST_CASE(NntpComponent_BatchContinuesIntoNextFileOfSameGroup, NntpFixture)
{
	auto article = [](const std::string& id)
	{
		return "222 0 <" + id + ">\r\n=ybegin line=128 size=5 name=test.bin\r\n" + std::string("\x92\x8f\x96\x96\x99") +
			   "\r\n=yend size=5 crc32=3610a686\r\n.\r\n";
	};
	ScriptServer server({"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n", article("a@x"), article("b@x")}, true);
	auto log = std::make_shared<CloseLog>();
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), PipelinedBatchConfig(*this, server.Port(), log)};

	component.SetPaused(true, false);
	BOOST_REQUIRE(component.Submit(Job(7, "a@x")));
	BOOST_REQUIRE(component.Submit(Job(8, "b@x")));
	component.SetPaused(false, false);
	auto results = WaitForResults(component, 2);
	component.Stop();

	BOOST_REQUIRE_EQUAL(results.size(), 2U);
	BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::Ok);
	BOOST_CHECK(results[1].report.outcome == nntp::ArticleOutcome::Ok);
	BOOST_CHECK_EQUAL(log->closes.load(), 2);
	BOOST_CHECK_EQUAL(log->successCloses.load(), 2);
}

// A cancel of one file in a shared batch leaves the articles of the other file in the queue: they get a new lease
// and finish, while only the canceled file is reported Canceled.
BOOST_FIXTURE_TEST_CASE(NntpComponent_CancelFileInSharedBatchKeepsOtherFile, NntpFixture)
{
	auto article = [](const std::string& id)
	{
		return "222 0 <" + id + ">\r\n=ybegin line=128 size=5 name=test.bin\r\n" + std::string("\x92\x8f\x96\x96\x99") +
			   "\r\n=yend size=5 crc32=3610a686\r\n.\r\n";
	};
	ScriptServer server({{"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n"},
						 {"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n", article("a@x")}},
						true);
	server.AllowSessions(2);
	auto log = std::make_shared<CloseLog>();
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), PipelinedBatchConfig(*this, server.Port(), log)};

	component.SetPaused(true, false);
	BOOST_REQUIRE(component.Submit(Job(7, "a@x")));
	BOOST_REQUIRE(component.Submit(Job(8, "b@x")));
	component.SetPaused(false, false);
	BOOST_REQUIRE(WaitForCommands(server, 3)); // GROUP and both BODY commands: the batch is in flight
	component.CancelFile(8);
	auto results = WaitForResults(component, 2);
	component.Stop();

	BOOST_REQUIRE_EQUAL(results.size(), 2U);
	const auto outcomeOf = [&results](const std::string& id)
	{
		const auto found =
			std::ranges::find_if(results, [&id](const nntp::ArticleResult& result) { return result.messageId == id; });
		return found == results.end() ? nntp::ArticleOutcome::Failed : found->report.outcome;
	};
	BOOST_CHECK(outcomeOf("a@x") == nntp::ArticleOutcome::Ok);
	BOOST_CHECK(outcomeOf("b@x") == nntp::ArticleOutcome::Canceled);
}

// The same holds when the batch's first file is cancelled: the second file moves to a new lease and succeeds.
BOOST_FIXTURE_TEST_CASE(NntpComponent_CancelFirstFileInSharedBatchKeepsSecondFile, NntpFixture)
{
	auto article = [](const std::string& id)
	{
		return "222 0 <" + id + ">\r\n=ybegin line=128 size=5 name=test.bin\r\n" + std::string("\x92\x8f\x96\x96\x99") +
			   "\r\n=yend size=5 crc32=3610a686\r\n.\r\n";
	};
	ScriptServer server({{"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n"},
						 {"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n", article("b@x")}},
						true);
	server.AllowSessions(2);
	auto log = std::make_shared<CloseLog>();
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), PipelinedBatchConfig(*this, server.Port(), log)};

	component.SetPaused(true, false);
	BOOST_REQUIRE(component.Submit(Job(7, "a@x")));
	BOOST_REQUIRE(component.Submit(Job(8, "b@x")));
	component.SetPaused(false, false);
	BOOST_REQUIRE(WaitForCommands(server, 3));
	component.CancelFile(7);
	auto results = WaitForResults(component, 2);
	component.Stop();

	BOOST_REQUIRE_EQUAL(results.size(), 2U);
	const auto outcomeOf = [&results](const std::string& id)
	{
		const auto found =
			std::ranges::find_if(results, [&id](const nntp::ArticleResult& result) { return result.messageId == id; });
		return found == results.end() ? nntp::ArticleOutcome::Failed : found->report.outcome;
	};
	BOOST_CHECK_MESSAGE(outcomeOf("a@x") == nntp::ArticleOutcome::Canceled,
						"a outcome: " << static_cast<int>(outcomeOf("a@x")));
	BOOST_CHECK_MESSAGE(outcomeOf("b@x") == nntp::ArticleOutcome::Ok,
						"b outcome: " << static_cast<int>(outcomeOf("b@x")));
}

// The server answers GROUP and then nothing, so the two-article batch stays in flight until the file is cancelled.
BOOST_FIXTURE_TEST_CASE(NntpComponent_CancelFileMidBatchReportsEveryArticleCanceled, NntpFixture)
{
	ScriptServer server({"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n"}, true);
	auto log = std::make_shared<CloseLog>();
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), PipelinedBatchConfig(*this, server.Port(), log)};

	component.SetPaused(true, false);
	BOOST_REQUIRE(component.Submit(Job(7, "a@x")));
	BOOST_REQUIRE(component.Submit(Job(7, "b@x")));
	component.SetPaused(false, false);
	BOOST_REQUIRE(WaitForCommands(server, 3)); // GROUP and both BODY commands: the batch is in flight
	component.CancelFile(7);
	auto results = WaitForResults(component, 2);
	component.Stop();

	BOOST_REQUIRE_EQUAL(results.size(), 2U);
	BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::Canceled);
	BOOST_CHECK(results[1].report.outcome == nntp::ArticleOutcome::Canceled);
	BOOST_CHECK_EQUAL(log->closes.load(), 2);
	BOOST_CHECK_EQUAL(log->successCloses.load(), 0);
}

// Stop() in the middle of a batch cancels it and reports each article once; nothing is requeued.
BOOST_FIXTURE_TEST_CASE(NntpComponent_StopMidBatchReportsEveryArticleCanceledOnce, NntpFixture)
{
	ScriptServer server({"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n"}, true);
	auto log = std::make_shared<CloseLog>();
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), PipelinedBatchConfig(*this, server.Port(), log)};

	component.SetPaused(true, false);
	BOOST_REQUIRE(component.Submit(Job(7, "a@x")));
	BOOST_REQUIRE(component.Submit(Job(7, "b@x")));
	component.SetPaused(false, false);
	BOOST_REQUIRE(WaitForCommands(server, 3));
	component.Stop();
	auto results = component.Completions().Drain();

	BOOST_REQUIRE_EQUAL(results.size(), 2U);
	BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::Canceled);
	BOOST_CHECK(results[1].report.outcome == nntp::ArticleOutcome::Canceled);
	BOOST_CHECK_EQUAL(log->closes.load(), 2);
}

// The server answers the first article and drops the connection before the second one: the first article is kept,
// the second one is charged the attempt and, with no other server and one retry, is published as a failure. Its
// report stays Pending as it does for a single article; the queue counts anything but Ok and Canceled as
// failed.
BOOST_FIXTURE_TEST_CASE(NntpComponent_SessionErrorMidBatchKeepsFinishedArticle, NntpFixture)
{
	auto article = [](const std::string& id)
	{
		return "222 0 <" + id + ">\r\n=ybegin line=128 size=5 name=test.bin\r\n" + std::string("\x92\x8f\x96\x96\x99") +
			   "\r\n=yend size=5 crc32=3610a686\r\n.\r\n";
	};
	ScriptServer server({"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n", article("a@x")}, true, true);
	auto log = std::make_shared<CloseLog>();
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), PipelinedBatchConfig(*this, server.Port(), log)};

	component.SetPaused(true, false);
	BOOST_REQUIRE(component.Submit(Job(7, "a@x")));
	BOOST_REQUIRE(component.Submit(Job(7, "b@x")));
	component.SetPaused(false, false);
	auto results = WaitForResults(component, 2);
	component.Stop();

	BOOST_REQUIRE_EQUAL(results.size(), 2U);
	BOOST_CHECK_EQUAL(results[0].messageId, "a@x");
	BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::Ok);
	BOOST_CHECK_EQUAL(results[1].messageId, "b@x");
	BOOST_CHECK(results[1].report.outcome == nntp::ArticleOutcome::Pending);
	BOOST_CHECK_EQUAL(log->closes.load(), 2);
	BOOST_CHECK_EQUAL(log->successCloses.load(), 1);
}

// Two articles of one file on a pipelined connection form one batch: the server gets both BODY commands before it
// answers either, and each article reaches its own sink, closed on success before its result.
BOOST_FIXTURE_TEST_CASE(NntpComponent_BatchOfTwoPipelinesBothArticlesWithOwnSinks, NntpFixture)
{
	auto article = [](const std::string& id)
	{
		return "222 0 <" + id + ">\r\n=ybegin line=128 size=5 name=test.bin\r\n" + std::string("\x92\x8f\x96\x96\x99") +
			   "\r\n=yend size=5 crc32=3610a686\r\n.\r\n";
	};
	ScriptServer server({"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n", article("a@x"), article("b@x")}, true);
	auto log = std::make_shared<CloseLog>();
	struct Created
	{
		std::mutex mutex;
		std::vector<std::string> ids;
	};
	auto created = std::make_shared<Created>();

	auto serverConfig = Server(1, server.Port());
	serverConfig.pipelining = nntp::PipelineMode::Pipelined;
	nntp::NntpComponentConfig config;
	config.submitCapacity = 4;
	config.servers = {serverConfig};
	config.articleRetries = 1;
	config.sinkFactory = [log, created](const nntp::ArticleJob& job)
	{
		std::lock_guard lock(created->mutex);
		created->ids.push_back(job.messageId);
		return std::make_unique<ClosingSink>(log);
	};
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	// Both jobs are queued before the first lease starts, so the head can take the second one with it.
	component.SetPaused(true, false);
	BOOST_REQUIRE(component.Submit(Job(7, "a@x")));
	BOOST_REQUIRE(component.Submit(Job(7, "b@x")));
	component.SetPaused(false, false);
	auto results = WaitForResults(component, 2);
	component.Stop();

	BOOST_REQUIRE_EQUAL(results.size(), 2U);
	BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::Ok);
	BOOST_CHECK(results[1].report.outcome == nntp::ArticleOutcome::Ok);
	BOOST_CHECK_EQUAL(log->closes.load(), 2);
	BOOST_CHECK_EQUAL(log->successCloses.load(), 2);
	std::lock_guard lock(created->mutex);
	BOOST_REQUIRE_EQUAL(created->ids.size(), 2U);
	BOOST_CHECK_EQUAL(created->ids[0], "a@x");
	BOOST_CHECK_EQUAL(created->ids[1], "b@x");
}


namespace
{

// The 222 answer to BODY of a short yEnc article, as the script server sends it.
std::string BodyReply(const std::string& id)
{
	return "222 0 <" + id + ">\r\n=ybegin line=128 size=5 name=test.bin\r\n" + std::string("\x92\x8f\x96\x96\x99") +
		   "\r\n=yend size=5 crc32=3610a686\r\n.\r\n";
}

// A disabled server is never dialed. A 430 from one active server at the same level moves the article to the next.
BOOST_FIXTURE_TEST_CASE(NntpComponent_ArticleMissingOnOneServerIsFoundOnAnother, NntpFixture)
{
	ScriptServer disabled({""});
	ScriptServer missing({"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n", "430 no such article\r\n"});
	ScriptServer found({"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n", BodyReply("a@x")});
	auto disabledConfig = Server(1, disabled.Port());
	disabledConfig.maxConnections = 0;
	nntp::NntpComponentConfig config;
	config.submitCapacity = 2;
	config.servers = {disabledConfig, Server(2, missing.Port()), Server(3, found.Port())};
	config.sinkFactory = NullSinks();
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	BOOST_REQUIRE(component.Submit(Job(7, "a@x")));
	auto results = WaitForResults(component, 1);
	component.Stop();
	BOOST_REQUIRE_EQUAL(results.size(), 1U);
	BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::Ok);
	BOOST_CHECK_EQUAL(results[0].serverId, 3);
}

// One server, one connection, null sinks: the articles complete or fail, with no disk involved.
nntp::NntpComponentConfig SingleServerConfig(const NntpFixture& fixture, uint16_t port, nntp::PipelineMode mode)
{
	auto serverConfig = fixture.Server(1, port);
	serverConfig.pipelining = mode;
	nntp::NntpComponentConfig config;
	config.submitCapacity = 2;
	config.servers = {serverConfig};
	config.sinkFactory = NullSinks();
	return config;
}

} // namespace

// Auto: one refused pipelined BODY is tolerated. The article is requeued and the same connection serves it, so the
// server is not pinned and both articles complete.
BOOST_FIXTURE_TEST_CASE(NntpComponent_SingleAutoRefusalIsTolerated, NntpFixture)
{
	ScriptServer server({"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n", BodyReply("a@x"),
						 "500 command not recognized\r\n", BodyReply("b@x")});
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), SingleServerConfig(*this, server.Port(), nntp::PipelineMode::Auto)};

	BOOST_REQUIRE(component.Submit(Job(7, "a@x")));
	BOOST_REQUIRE(component.Submit(Job(7, "b@x")));
	auto results = WaitForResults(component, 2);
	component.Stop();

	BOOST_REQUIRE_EQUAL(results.size(), 2U);
	BOOST_CHECK(std::ranges::all_of(results, [](const nntp::ArticleResult& r)
									{ return r.report.outcome == nntp::ArticleOutcome::Ok; }));
	BOOST_CHECK_EQUAL(server.Accepts(), 1);
	BOOST_CHECK(!network::nntp::NntpComponentTest::PipeliningRejected(component, 1));
}

// Pipelined: two refused batches in a row (no article succeeds between them) block the server. Its articles climb to
// the next level, served by a second server. The refusing server gets no new session.
BOOST_FIXTURE_TEST_CASE(NntpComponent_PipelinedRefusalBlocksServerAndArticleClimbsLevel, NntpFixture)
{
	ScriptServer refusing({"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n", "500 command not recognized\r\n",
						   "500 command not recognized\r\n", "500 command not recognized\r\n",
						   "500 command not recognized\r\n", "500 command not recognized\r\n",
						   "500 command not recognized\r\n", "500 command not recognized\r\n",
						   "500 command not recognized\r\n"});
	ScriptServer backup({"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n", BodyReply("a@x"), BodyReply("b@x"),
						 BodyReply("c@x"), BodyReply("d@x")});
	async::ExecutorPool control{1};
	nntp::NntpComponentConfig config = SingleServerConfig(*this, refusing.Port(), nntp::PipelineMode::Pipelined);
	config.submitCapacity = 4;
	auto second = Server(2, backup.Port());
	second.view.level = 1;
	config.servers.push_back(second);
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	for (const char* id : {"a@x", "b@x", "c@x", "d@x"})
	{
		BOOST_REQUIRE(component.Submit(Job(7, id)));
	}
	auto results = WaitForResults(component, 4);
	component.Stop();

	BOOST_REQUIRE_EQUAL(results.size(), 4U);
	BOOST_CHECK(std::ranges::all_of(results, [](const nntp::ArticleResult& r)
									{ return r.report.outcome == nntp::ArticleOutcome::Ok; }));
	BOOST_CHECK_EQUAL(refusing.Accepts(), 1);
	BOOST_CHECK_EQUAL(backup.Accepts(), 1);
	BOOST_CHECK(network::nntp::NntpComponentTest::PipeliningRejected(component, 1));
}

// Pipelined, sole server: two refused batches block the server. Its articles are not failed. They wait in the queue
// until the configuration is reloaded, and the reload uses the server again.
BOOST_FIXTURE_TEST_CASE(NntpComponent_PipelinedRefusalWaitsForReload, NntpFixture)
{
	ScriptServer server({{"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n", "500 command not recognized\r\n",
						  "500 command not recognized\r\n", "500 command not recognized\r\n",
						  "500 command not recognized\r\n"},
						 {"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n", BodyReply("a@x"), BodyReply("b@x")}});
	server.AllowSessions(2);
	async::ExecutorPool control{1};
	auto config = SingleServerConfig(*this, server.Port(), nntp::PipelineMode::Pipelined);
	config.submitCapacity = 4;
	const auto servers = config.servers;
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	BOOST_REQUIRE(component.Submit(Job(7, "a@x")));
	BOOST_REQUIRE(component.Submit(Job(7, "b@x")));
	std::this_thread::sleep_for(100ms);
	BOOST_CHECK(component.Completions().Drain().empty());
	BOOST_CHECK_EQUAL(component.Capacity(), 2U); // both are queued, not failed

	component.SetServers(servers);
	auto results = WaitForResults(component, 2);
	component.Stop();

	BOOST_REQUIRE_EQUAL(results.size(), 2U);
	BOOST_CHECK(std::ranges::all_of(results, [](const nntp::ArticleResult& r)
									{ return r.report.outcome == nntp::ArticleOutcome::Ok; }));
	BOOST_CHECK_EQUAL(server.Accepts(), 2);
}

// The count is per server: one refusal is tolerated, a second one with no success between pins Auto, and a success
// clears the count, so refusals separated by a success never pin.
BOOST_FIXTURE_TEST_CASE(NntpComponent_SecondRefusalWithoutSuccessPinsAuto, NntpFixture)
{
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), SingleServerConfig(*this, 1, nntp::PipelineMode::Auto)};

	BOOST_CHECK(!network::nntp::NntpComponentTest::RefusePipelining(component, 1));
	BOOST_CHECK(!network::nntp::NntpComponentTest::PipeliningRejected(component, 1));
	const auto mode = network::nntp::NntpComponentTest::RefusePipelining(component, 1);
	BOOST_REQUIRE(mode.has_value());
	BOOST_CHECK(*mode == nntp::PipelineMode::Auto);
	BOOST_CHECK(network::nntp::NntpComponentTest::PipeliningRejected(component, 1));
}

BOOST_FIXTURE_TEST_CASE(NntpComponent_SuccessBetweenRefusalsResetsCount, NntpFixture)
{
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), SingleServerConfig(*this, 1, nntp::PipelineMode::Auto)};

	BOOST_CHECK(!network::nntp::NntpComponentTest::RefusePipelining(component, 1));
	network::nntp::NntpComponentTest::AcceptPipelining(component, 1);
	BOOST_CHECK(!network::nntp::NntpComponentTest::RefusePipelining(component, 1));
	BOOST_CHECK(!network::nntp::NntpComponentTest::PipeliningRejected(component, 1));
}

// A reload is a new configuration: a refusal from before it does not count toward a pin after it.
BOOST_FIXTURE_TEST_CASE(NntpComponent_ReloadClearsRefusalCount, NntpFixture)
{
	async::ExecutorPool control{1};
	auto config = SingleServerConfig(*this, 1, nntp::PipelineMode::Auto);
	const auto servers = config.servers;
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	BOOST_CHECK(!network::nntp::NntpComponentTest::RefusePipelining(component, 1));
	component.SetServers(servers);
	BOOST_CHECK(!network::nntp::NntpComponentTest::RefusePipelining(component, 1));
	BOOST_CHECK(!network::nntp::NntpComponentTest::PipeliningRejected(component, 1));
}

// A pinned Auto server drops every connection to one request at its next claim, and a reload restores the depth at
// the next claim without closing the connection.
BOOST_FIXTURE_TEST_CASE(NntpComponent_PinnedServerFollowsToOneRequest, NntpFixture)
{
	async::ExecutorPool control{1};
	auto config = SingleServerConfig(*this, 1, nntp::PipelineMode::Auto);
	const auto servers = config.servers;
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};
	nntp::PipelineWindow pipeline(2, 16);
	pipeline.Follow(8);
	BOOST_REQUIRE_GT(pipeline.Window(), 1U);

	BOOST_CHECK(!network::nntp::NntpComponentTest::RefusePipelining(component, 1));
	BOOST_REQUIRE(network::nntp::NntpComponentTest::RefusePipelining(component, 1).has_value());
	network::nntp::NntpComponentTest::FollowDepth(component, 1, pipeline);
	BOOST_CHECK_EQUAL(pipeline.Window(), 1U);

	component.SetServers(servers);
	network::nntp::NntpComponentTest::FollowDepth(component, 1, pipeline);
	BOOST_CHECK_GT(pipeline.Window(), 1U);
}

// A live connection that pipelined before a reload to Sequential is held at one request at its next claim.
BOOST_FIXTURE_TEST_CASE(NntpComponent_ReloadToSequentialLowersLiveWindow, NntpFixture)
{
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), SingleServerConfig(*this, 1, nntp::PipelineMode::Auto)};
	const auto sequential = SingleServerConfig(*this, 1, nntp::PipelineMode::Sequential).servers;
	nntp::PipelineWindow pipeline(2, 16);
	pipeline.Follow(8);
	BOOST_REQUIRE_GT(pipeline.Window(), 1U);

	component.SetServers(sequential);
	network::nntp::NntpComponentTest::FollowDepth(component, 1, pipeline);
	BOOST_CHECK_EQUAL(pipeline.Window(), 1U);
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

// Sequential never pipelines, so a server cannot refuse it and nothing is recorded.
BOOST_FIXTURE_TEST_CASE(NntpComponent_SequentialNeverRecordsRefusal, NntpFixture)
{
	ScriptServer server({"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n", BodyReply("a@x"), BodyReply("b@x")});
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), SingleServerConfig(*this, server.Port(), nntp::PipelineMode::Sequential)};

	BOOST_REQUIRE(component.Submit(Job(7, "a@x")));
	BOOST_REQUIRE(component.Submit(Job(7, "b@x")));
	auto results = WaitForResults(component, 2);
	component.Stop();

	BOOST_REQUIRE_EQUAL(results.size(), 2U);
	BOOST_CHECK(std::ranges::all_of(results, [](const nntp::ArticleResult& r)
									{ return r.report.outcome == nntp::ArticleOutcome::Ok; }));
	BOOST_CHECK(!network::nntp::NntpComponentTest::PipeliningRejected(component, 1));
}

// The reply delay stands for the round trip, so the greeting waits for it as well.
BOOST_AUTO_TEST_CASE(ScriptServer_ReplyDelayHoldsGreeting)
{
	ScriptServer server({"200 ready\r\n"});
	server.SetReplyDelay(100ms);
	asio::io_context context;
	asio::ip::tcp::socket client(context);
	const auto start = std::chrono::steady_clock::now();
	client.connect({asio::ip::make_address("127.0.0.1"), server.Port()});
	asio::streambuf greeting;
	asio::read_until(client, greeting, "\n");
	BOOST_CHECK_GE(std::chrono::steady_clock::now() - start, 100ms);
}

// Settlements of the articles of a test, taken by the test when it decides the disk side is done.
struct DeferredSettles
{
	std::mutex mutex;
	std::vector<std::function<void(bool)>> callbacks;
};

// Keeps each article's settlement until the test calls it, so its result cannot be published before that.
class DeferredSettleSink final : public nntp::ArticleSink
{
public:
	DeferredSettleSink(std::shared_ptr<CloseLog> log, std::shared_ptr<DeferredSettles> settles)
		: m_log(std::move(log)), m_settles(std::move(settles))
	{
	}
	Awaitable<Result<void>> Begin(const nntp::ArticleMeta&, int64_t) override { co_return Result<void>{}; }
	Awaitable<Result<void>> Write(std::span<const char>) override { co_return Result<void>{}; }
	Awaitable<Result<void>> End(const nntp::ArticleMeta&) override { co_return Result<void>{}; }
	Awaitable<void> Close(bool success) override
	{
		++m_log->closes;
		if (success)
		{
			++m_log->successCloses;
		}
		co_return;
	}
	void OnSettled(std::function<void(bool)> settled) override
	{
		std::lock_guard lock(m_settles->mutex);
		m_settles->callbacks.push_back(std::move(settled));
	}

private:
	std::shared_ptr<CloseLog> m_log;
	std::shared_ptr<DeferredSettles> m_settles;
};

// Close(true) waits a short timer on the lease's executor and reports entry, so a test can cancel while it waits.
class WaitingCloseSink final : public nntp::ArticleSink
{
public:
	WaitingCloseSink(std::shared_ptr<CloseLog> log, std::shared_ptr<std::atomic<bool>> entered)
		: m_log(std::move(log)), m_entered(std::move(entered))
	{
	}
	Awaitable<Result<void>> Begin(const nntp::ArticleMeta&, int64_t) override { co_return Result<void>{}; }
	Awaitable<Result<void>> Write(std::span<const char>) override { co_return Result<void>{}; }
	Awaitable<Result<void>> End(const nntp::ArticleMeta&) override { co_return Result<void>{}; }
	Awaitable<void> Close(bool success) override
	{
		++m_log->closes;
		if (success)
		{
			++m_log->successCloses;
			*m_entered = true;
			asio::steady_timer hold(co_await asio::this_coro::executor, 200ms);
			co_await hold.async_wait(asio::use_awaitable);
		}
		co_return;
	}

private:
	std::shared_ptr<CloseLog> m_log;
	std::shared_ptr<std::atomic<bool>> m_entered;
};

// Close(success) throws when the test picks that outcome; the article's bytes always succeed.
class PickyCloseSink final : public nntp::ArticleSink
{
public:
	PickyCloseSink(std::shared_ptr<CloseLog> log, bool throwOnSuccess, bool throwOnFailure)
		: m_log(std::move(log)), m_throwOnSuccess(throwOnSuccess), m_throwOnFailure(throwOnFailure)
	{
	}
	Awaitable<Result<void>> Begin(const nntp::ArticleMeta&, int64_t) override { co_return Result<void>{}; }
	Awaitable<Result<void>> Write(std::span<const char>) override { co_return Result<void>{}; }
	Awaitable<Result<void>> End(const nntp::ArticleMeta&) override { co_return Result<void>{}; }
	Awaitable<void> Close(bool success) override
	{
		++m_log->closes;
		if (success)
		{
			++m_log->successCloses;
		}
		if (success ? m_throwOnSuccess : m_throwOnFailure)
		{
			throw std::runtime_error("sink failure");
		}
		co_return;
	}

private:
	std::shared_ptr<CloseLog> m_log;
	bool m_throwOnSuccess;
	bool m_throwOnFailure;
};

// Two articles of one file, each sink settled by the test: every result waits for its own settlement.
BOOST_FIXTURE_TEST_CASE(NntpComponent_EachArticlePublishesAfterItsOwnSettlement, NntpFixture)
{
	auto article = [](const std::string& id)
	{
		return "222 0 <" + id + ">\r\n=ybegin line=128 size=5 name=test.bin\r\n" + std::string("\x92\x8f\x96\x96\x99") +
			   "\r\n=yend size=5 crc32=3610a686\r\n.\r\n";
	};
	ScriptServer server({"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n", article("a@x"), article("b@x")}, true);
	auto log = std::make_shared<CloseLog>();
	auto settles = std::make_shared<DeferredSettles>();
	auto serverConfig = Server(1, server.Port());
	serverConfig.pipelining = nntp::PipelineMode::Pipelined;
	nntp::NntpComponentConfig config;
	config.submitCapacity = 4;
	config.servers = {serverConfig};
	config.articleRetries = 1;
	config.sinkFactory = [log, settles](const nntp::ArticleJob&)
	{ return std::make_unique<DeferredSettleSink>(log, settles); };
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	component.SetPaused(true, false);
	BOOST_REQUIRE(component.Submit(Job(7, "a@x")));
	BOOST_REQUIRE(component.Submit(Job(7, "b@x")));
	component.SetPaused(false, false);
	BOOST_REQUIRE(WaitForCommands(server, 3)); // GROUP and both BODY commands
	for (int i = 0; i < 300 && log->closes.load() < 2; ++i)
	{
		std::this_thread::sleep_for(10ms);
	}
	BOOST_REQUIRE_EQUAL(log->closes.load(), 2);
	BOOST_CHECK(component.Completions().Drain().empty());

	std::vector<std::function<void(bool)>> callbacks;
	{
		std::lock_guard lock(settles->mutex);
		callbacks = settles->callbacks;
	}
	BOOST_REQUIRE_EQUAL(callbacks.size(), 2U);
	callbacks[0](true);
	auto first = WaitForResults(component, 1);
	BOOST_REQUIRE_EQUAL(first.size(), 1U);
	BOOST_CHECK_EQUAL(first[0].messageId, "a@x");
	BOOST_CHECK(first[0].report.outcome == nntp::ArticleOutcome::Ok);
	callbacks[1](true);
	auto second = WaitForResults(component, 1);
	component.Stop();

	BOOST_REQUIRE_EQUAL(second.size(), 1U);
	BOOST_CHECK_EQUAL(second[0].messageId, "b@x");
	BOOST_CHECK(second[0].report.outcome == nntp::ArticleOutcome::Ok);
}

// a@x is settled by the server and its Close(true) waits; CancelFile arrives during that wait. The close is not
// interrupted: a@x finishes its output once and is published Ok; b@x, not yet settled, is Canceled.
BOOST_FIXTURE_TEST_CASE(NntpComponent_CancelDuringCloseFinishesOutputOnce, NntpFixture)
{
	auto article = [](const std::string& id)
	{
		return "222 0 <" + id + ">\r\n=ybegin line=128 size=5 name=test.bin\r\n" + std::string("\x92\x8f\x96\x96\x99") +
			   "\r\n=yend size=5 crc32=3610a686\r\n.\r\n";
	};
	ScriptServer server({"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n", article("a@x"), article("b@x")}, true);
	auto logA = std::make_shared<CloseLog>();
	auto logB = std::make_shared<CloseLog>();
	auto entered = std::make_shared<std::atomic<bool>>(false);
	auto serverConfig = Server(1, server.Port());
	serverConfig.pipelining = nntp::PipelineMode::Pipelined;
	nntp::NntpComponentConfig config;
	config.submitCapacity = 4;
	config.servers = {serverConfig};
	config.articleRetries = 1;
	config.sinkFactory = [logA, logB, entered](const nntp::ArticleJob& job)
	{ return std::make_unique<WaitingCloseSink>(job.messageId == "a@x" ? logA : logB, entered); };
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	component.SetPaused(true, false);
	BOOST_REQUIRE(component.Submit(Job(7, "a@x")));
	BOOST_REQUIRE(component.Submit(Job(7, "b@x")));
	component.SetPaused(false, false);
	WaitUntil([&entered] { return entered->load(); });
	BOOST_REQUIRE(entered->load());
	component.CancelFile(7);
	auto results = WaitForResults(component, 2);
	component.Stop();

	BOOST_REQUIRE_EQUAL(results.size(), 2U);
	const std::set<std::string> ids{results[0].messageId, results[1].messageId};
	BOOST_CHECK(ids == (std::set<std::string>{"a@x", "b@x"}));
	const auto outcomeOf = [&results](const std::string& id)
	{
		return std::ranges::find_if(results, [&id](const nntp::ArticleResult& r) { return r.messageId == id; })
			->report.outcome;
	};
	BOOST_CHECK(outcomeOf("a@x") == nntp::ArticleOutcome::Ok);
	BOOST_CHECK(outcomeOf("b@x") == nntp::ArticleOutcome::Canceled);
	BOOST_CHECK_EQUAL(logA->closes.load(), 1);
	BOOST_CHECK_EQUAL(logA->successCloses.load(), 1);
	BOOST_CHECK_EQUAL(logB->closes.load(), 1);
	BOOST_CHECK(component.Completions().Drain().empty());
}

// The same wait as above, ended by Stop(): Stop returns only after the lease reported both articles.
BOOST_FIXTURE_TEST_CASE(NntpComponent_StopDuringCloseFinishesOutputOnce, NntpFixture)
{
	auto article = [](const std::string& id)
	{
		return "222 0 <" + id + ">\r\n=ybegin line=128 size=5 name=test.bin\r\n" + std::string("\x92\x8f\x96\x96\x99") +
			   "\r\n=yend size=5 crc32=3610a686\r\n.\r\n";
	};
	ScriptServer server({"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n", article("a@x"), article("b@x")}, true);
	auto logA = std::make_shared<CloseLog>();
	auto logB = std::make_shared<CloseLog>();
	auto entered = std::make_shared<std::atomic<bool>>(false);
	auto serverConfig = Server(1, server.Port());
	serverConfig.pipelining = nntp::PipelineMode::Pipelined;
	nntp::NntpComponentConfig config;
	config.submitCapacity = 4;
	config.servers = {serverConfig};
	config.articleRetries = 1;
	config.sinkFactory = [logA, logB, entered](const nntp::ArticleJob& job)
	{ return std::make_unique<WaitingCloseSink>(job.messageId == "a@x" ? logA : logB, entered); };
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	component.SetPaused(true, false);
	BOOST_REQUIRE(component.Submit(Job(7, "a@x")));
	BOOST_REQUIRE(component.Submit(Job(7, "b@x")));
	component.SetPaused(false, false);
	WaitUntil([&entered] { return entered->load(); });
	BOOST_REQUIRE(entered->load());
	component.Stop();
	auto results = component.Completions().Drain();

	BOOST_REQUIRE_EQUAL(results.size(), 2U);
	const std::set<std::string> ids{results[0].messageId, results[1].messageId};
	BOOST_CHECK(ids == (std::set<std::string>{"a@x", "b@x"}));
	const auto outcomeOf = [&results](const std::string& id)
	{
		return std::ranges::find_if(results, [&id](const nntp::ArticleResult& r) { return r.messageId == id; })
			->report.outcome;
	};
	BOOST_CHECK(outcomeOf("a@x") == nntp::ArticleOutcome::Ok);
	BOOST_CHECK(outcomeOf("b@x") == nntp::ArticleOutcome::Canceled);
	BOOST_CHECK_EQUAL(logA->closes.load(), 1);
	BOOST_CHECK_EQUAL(logA->successCloses.load(), 1);
	BOOST_CHECK_EQUAL(logB->closes.load(), 1);
	BOOST_CHECK(component.Completions().Drain().empty());
}

// b@x's discarding Close throws after the session ends: c@x is still closed, b@x fails once, and c@x is served by the
// next session. a@x, answered before the failure, keeps its Ok.
BOOST_FIXTURE_TEST_CASE(NntpComponent_CloseFalseThrowsStillClosesOthersAndPublishesOnce, NntpFixture)
{
	auto article = [](const std::string& id)
	{
		return "222 0 <" + id + ">\r\n=ybegin line=128 size=5 name=test.bin\r\n" + std::string("\x92\x8f\x96\x96\x99") +
			   "\r\n=yend size=5 crc32=3610a686\r\n.\r\n";
	};
	const std::initializer_list<std::vector<std::string>> sessions = {
		{"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n", article("a@x")},
		{"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n", article("c@x")}};
	ScriptServer server(sessions, true, true);
	server.AllowSessions(2);
	auto serverConfig = Server(1, server.Port());
	serverConfig.pipelining = nntp::PipelineMode::Pipelined;
	const std::map<std::string, std::shared_ptr<CloseLog>> logs{{"a@x", std::make_shared<CloseLog>()},
																{"b@x", std::make_shared<CloseLog>()},
																{"c@x", std::make_shared<CloseLog>()}};
	nntp::NntpComponentConfig config;
	config.submitCapacity = 4;
	config.servers = {serverConfig};
	config.articleRetries = 1;
	config.sinkFactory = [logs](const nntp::ArticleJob& job)
	{ return std::make_unique<PickyCloseSink>(logs.at(job.messageId), false, job.messageId == "b@x"); };
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	component.SetPaused(true, false);
	BOOST_REQUIRE(component.Submit(Job(7, "a@x")));
	BOOST_REQUIRE(component.Submit(Job(7, "b@x")));
	BOOST_REQUIRE(component.Submit(Job(7, "c@x")));
	component.SetPaused(false, false);
	auto results = WaitForResults(component, 3);
	component.Stop();

	BOOST_REQUIRE_EQUAL(results.size(), 3U);
	BOOST_CHECK_EQUAL(results[0].messageId, "a@x");
	BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::Ok);
	BOOST_CHECK_EQUAL(results[1].messageId, "b@x");
	BOOST_CHECK(results[1].report.outcome == nntp::ArticleOutcome::Failed);
	BOOST_CHECK(results[1].report.error == network::Error::LocalFailure);
	BOOST_CHECK_EQUAL(results[2].messageId, "c@x");
	BOOST_CHECK(results[2].report.outcome == nntp::ArticleOutcome::Ok);
	BOOST_CHECK_EQUAL(logs.at("a@x")->closes.load(), 1);
	BOOST_CHECK_EQUAL(logs.at("b@x")->closes.load(), 1);
	BOOST_CHECK_EQUAL(logs.at("c@x")->closes.load(), 2);
	BOOST_CHECK_EQUAL(logs.at("c@x")->successCloses.load(), 1);
	BOOST_CHECK(component.Completions().Drain().empty());
}

// a@x's Close(true) throws while its reply is settled: the lease closes a@x again to discard it, fails it once, and
// b@x, sent but not answered, is served by the next session.
BOOST_FIXTURE_TEST_CASE(NntpComponent_SettleThrowsFailsFrontOnceRestRequeued, NntpFixture)
{
	auto article = [](const std::string& id)
	{
		return "222 0 <" + id + ">\r\n=ybegin line=128 size=5 name=test.bin\r\n" + std::string("\x92\x8f\x96\x96\x99") +
			   "\r\n=yend size=5 crc32=3610a686\r\n.\r\n";
	};
	const std::initializer_list<std::vector<std::string>> sessions = {
		{"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n", article("a@x")},
		{"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n", article("b@x")}};
	ScriptServer server(sessions, true, true);
	server.AllowSessions(2);
	auto serverConfig = Server(1, server.Port());
	serverConfig.pipelining = nntp::PipelineMode::Pipelined;
	const std::map<std::string, std::shared_ptr<CloseLog>> logs{{"a@x", std::make_shared<CloseLog>()},
																{"b@x", std::make_shared<CloseLog>()}};
	nntp::NntpComponentConfig config;
	config.submitCapacity = 4;
	config.servers = {serverConfig};
	config.articleRetries = 1;
	config.sinkFactory = [logs](const nntp::ArticleJob& job)
	{ return std::make_unique<PickyCloseSink>(logs.at(job.messageId), job.messageId == "a@x", false); };
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	component.SetPaused(true, false);
	BOOST_REQUIRE(component.Submit(Job(7, "a@x")));
	BOOST_REQUIRE(component.Submit(Job(7, "b@x")));
	component.SetPaused(false, false);
	auto results = WaitForResults(component, 2);
	component.Stop();

	BOOST_REQUIRE_EQUAL(results.size(), 2U);
	BOOST_CHECK_EQUAL(results[0].messageId, "a@x");
	BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::Failed);
	BOOST_CHECK(results[0].report.error == network::Error::LocalFailure);
	BOOST_CHECK_EQUAL(results[1].messageId, "b@x");
	BOOST_CHECK(results[1].report.outcome == nntp::ArticleOutcome::Ok);
	BOOST_CHECK_EQUAL(logs.at("a@x")->closes.load(), 2);
	BOOST_CHECK_EQUAL(logs.at("a@x")->successCloses.load(), 1);
	BOOST_CHECK(component.Completions().Drain().empty());
}

// The sink factory fails with bad_alloc when b@x is pulled behind a@x. a@x is charged the failed attempt; b@x was
// never sent and is served by the next session. Each article gets one result and none is lost.
BOOST_FIXTURE_TEST_CASE(NntpComponent_SinkFactoryBadAllocLosesNoArticle, NntpFixture)
{
	auto article = [](const std::string& id)
	{
		return "222 0 <" + id + ">\r\n=ybegin line=128 size=5 name=test.bin\r\n" + std::string("\x92\x8f\x96\x96\x99") +
			   "\r\n=yend size=5 crc32=3610a686\r\n.\r\n";
	};
	const std::initializer_list<std::vector<std::string>> sessions = {
		{"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n", article("a@x")},
		{"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n", article("b@x")}};
	ScriptServer server(sessions, true, true);
	server.AllowSessions(2);
	auto serverConfig = Server(1, server.Port());
	serverConfig.pipelining = nntp::PipelineMode::Pipelined;
	auto created = std::make_shared<std::atomic<int>>(0);
	nntp::NntpComponentConfig config;
	config.submitCapacity = 4;
	config.servers = {serverConfig};
	config.articleRetries = 1;
	config.sinkFactory = [created](const nntp::ArticleJob&) -> std::unique_ptr<nntp::ArticleSink>
	{
		if (++*created == 2)
		{
			throw std::bad_alloc();
		}
		return std::make_unique<NullSink>();
	};
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	component.SetPaused(true, false);
	BOOST_REQUIRE(component.Submit(Job(7, "a@x")));
	BOOST_REQUIRE(component.Submit(Job(7, "b@x")));
	component.SetPaused(false, false);
	auto results = WaitForResults(component, 2);
	component.Stop();

	BOOST_REQUIRE_EQUAL(results.size(), 2U);
	BOOST_CHECK_EQUAL(results[0].messageId, "a@x");
	// The session error is charged to a@x as an out-of-memory report: the error is the only field pinned here.
	BOOST_CHECK(results[0].report.error == network::Error::ResourceExhausted);
	BOOST_CHECK_EQUAL(results[1].messageId, "b@x");
	BOOST_CHECK(results[1].report.outcome == nntp::ArticleOutcome::Ok);
	BOOST_CHECK(component.Completions().Drain().empty());
}

// The first session answers a@x and then ends its stream: b@x and c@x were sent but not answered. They return to the
// queue in their order, so the next session serves them as b@x then c@x.
BOOST_FIXTURE_TEST_CASE(NntpComponent_UnansweredArticlesReturnInQueueOrder, NntpFixture)
{
	auto article = [](const std::string& id)
	{
		return "222 0 <" + id + ">\r\n=ybegin line=128 size=5 name=test.bin\r\n" + std::string("\x92\x8f\x96\x96\x99") +
			   "\r\n=yend size=5 crc32=3610a686\r\n.\r\n";
	};
	const std::initializer_list<std::vector<std::string>> sessions = {
		{"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n", article("a@x")},
		{"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n", article("b@x"), article("c@x")}};
	ScriptServer server(sessions, true, true);
	server.AllowSessions(2);
	auto serverConfig = Server(1, server.Port());
	serverConfig.pipelining = nntp::PipelineMode::Pipelined;
	nntp::NntpComponentConfig config;
	config.submitCapacity = 4;
	config.servers = {serverConfig};
	config.articleRetries = 3;
	config.sinkFactory = NullSinks();
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	component.SetPaused(true, false);
	BOOST_REQUIRE(component.Submit(Job(7, "a@x")));
	BOOST_REQUIRE(component.Submit(Job(7, "b@x")));
	BOOST_REQUIRE(component.Submit(Job(7, "c@x")));
	component.SetPaused(false, false);
	auto results = WaitForResults(component, 3);
	component.Stop();

	BOOST_REQUIRE_EQUAL(results.size(), 3U);
	BOOST_CHECK_EQUAL(results[0].messageId, "a@x");
	BOOST_CHECK_EQUAL(results[1].messageId, "b@x");
	BOOST_CHECK_EQUAL(results[2].messageId, "c@x");
	BOOST_CHECK(std::ranges::all_of(results, [](const nntp::ArticleResult& r)
									{ return r.report.outcome == nntp::ArticleOutcome::Ok; }));
}

// Six articles of a larger file on two connections: both connections are dialed and the file completes. Wall-clock
// bounds on the fake server's 100 ms replies flake on loaded runners, so the check is on the connections used.
BOOST_FIXTURE_TEST_CASE(NntpComponent_LargerFileFinishesOnBothConnections, NntpFixture)
{
	const std::vector<std::string> session = {"200 ready\r\n",	"211 1 1 1 alt.binaries.test\r\n", "430 no such article\r\n",
											  "430 no such article\r\n", "430 no such article\r\n",	"430 no such article\r\n",
											  "430 no such article\r\n", "430 no such article\r\n"};
	ScriptServer server(std::initializer_list<std::vector<std::string>>{session, session});
	server.AllowSessions(2);
	server.SetReplyDelay(100ms);
	nntp::NntpComponentConfig config;
	config.submitCapacity = 6;
	auto serverConfig = Server(1, server.Port());
	serverConfig.maxConnections = 2;
	serverConfig.pipelining = nntp::PipelineMode::Sequential;
	config.servers = {serverConfig};
	config.sinkFactory = NullSinks();
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	for (const char* id : {"a@x", "b@x", "c@x", "d@x", "e@x", "f@x"})
	{
		BOOST_REQUIRE(component.Submit(Job(7, id)));
	}
	auto results = WaitForResults(component, 6);
	component.Stop();

	BOOST_REQUIRE_EQUAL(results.size(), 6U);
	BOOST_CHECK_EQUAL(server.Accepts(), 2);
}

// Eight articles of a file on two pipelined connections: both connections are dialed and the file completes.
BOOST_FIXTURE_TEST_CASE(NntpComponent_PipelinedTailSharedByConnections, NntpFixture)
{
	std::vector<std::string> session = {"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n"};
	session.insert(session.end(), 8, "430 no such article\r\n");
	ScriptServer server(std::initializer_list<std::vector<std::string>>{session, session});
	server.AllowSessions(2);
	server.SetReplyDelay(100ms);
	nntp::NntpComponentConfig config;
	config.submitCapacity = 8;
	auto serverConfig = Server(1, server.Port());
	serverConfig.maxConnections = 2;
	serverConfig.pipelining = nntp::PipelineMode::Pipelined;
	config.servers = {serverConfig};
	config.sinkFactory = NullSinks();
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	for (const char* id : {"a@x", "b@x", "c@x", "d@x", "e@x", "f@x", "g@x", "h@x"})
	{
		BOOST_REQUIRE(component.Submit(Job(7, id)));
	}
	auto results = WaitForResults(component, 8);
	component.Stop();

	BOOST_REQUIRE_EQUAL(results.size(), 8U);
	BOOST_CHECK_EQUAL(server.Accepts(), 2);
}

// The server has no such group: every article of the lease is not found there, and the lease reports NotFound.
BOOST_FIXTURE_TEST_CASE(NntpComponent_NoSuchGroupReportsNotFound, NntpFixture)
{
	ScriptServer server({"200 ready\r\n", "411 no such group\r\n"});
	nntp::NntpComponentConfig config;
	config.submitCapacity = 2;
	config.servers = {Server(1, server.Port())};
	config.sinkFactory = NullSinks();
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), std::move(config)};

	BOOST_REQUIRE(component.Submit(Job(7, "a@x")));
	auto results = WaitForResults(component, 1);
	component.Stop();

	BOOST_REQUIRE_EQUAL(results.size(), 1U);
	BOOST_CHECK_EQUAL(results[0].messageId, "a@x");
	BOOST_CHECK(results[0].report.outcome == nntp::ArticleOutcome::NotFound);
}

// A resume after a pump has run posts a pump of its own: the pump that ran cleared the pending mark, so the resume is
// not coalesced away. DrainControl makes each earlier pump finish first, so the test does not depend on timing.
BOOST_FIXTURE_TEST_CASE(NntpComponent_ResumeAfterAPumpRunsIsPumped, NntpFixture)
{
	ScriptServer server({"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n", BodyReply("a@x")});
	async::ExecutorPool control{1};
	nntp::NntpComponent component{pool, std::make_unique<nntp::DialConnectorFactory>(network.GetTlsContexts()),
								  control.At(0), SingleServerConfig(*this, server.Port(), nntp::PipelineMode::Sequential)};
	component.SetPaused(true, false);
	DrainControl(control);
	BOOST_REQUIRE(component.Submit(Job(7, "a@x")));
	DrainControl(control);
	component.SetPaused(false, false);
	auto results = WaitForResults(component, 1);
	component.Stop();
	BOOST_CHECK_EQUAL(results.size(), 1U);
}

BOOST_AUTO_TEST_SUITE_END()
