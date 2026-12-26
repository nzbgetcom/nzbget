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

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <future>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <vector>

#include <boost/asio/experimental/concurrent_channel.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_awaitable.hpp>

#include "ArticleCache.h"
#include "ArticleWriteSink.h"
#include "ArticleWriter.h"
#include "DiskComponent.h"
#include "DownloadInfo.h"
#include "HistoryCoordinator.h"
#include "NetworkComponent.h"
#include "NntpComponent.h"
#include "OpenFiles.h"
#include "Options.h"
#include "QueueCoordinator.h"
#include "QueueEditor.h"
#include "ServerPool.h"
#include "StatMeter.h"
#include "WorkerService.h"
#include "WorkState.h"

// Reaches the token registry and result handling of QueueCoordinator without a running thread.
class QueueCoordinatorTest
{
public:
	static void Track(QueueCoordinator& queueCoordinator, uint64_t token, FileInfo* fileInfo, ArticleInfo* articleInfo,
					  int articleIndex = 0)
	{
		queueCoordinator.m_outstanding[token] = {fileInfo, articleInfo, articleIndex, nullptr, nullptr};
	}

	static size_t OutstandingCount(QueueCoordinator& queueCoordinator) { return queueCoordinator.m_outstanding.size(); }
	// For a test that polls while the pump runs: the pump changes the table under the queue guard.
	static size_t OutstandingCountGuarded(QueueCoordinator& queueCoordinator)
	{
		GuardedDownloadQueue downloadQueue = DownloadQueue::Guard();
		return queueCoordinator.m_outstanding.size();
	}
	static void Wake(QueueCoordinator& queueCoordinator) { queueCoordinator.WakeUp(); }

	static void TrackFileCompletion(QueueCoordinator& queueCoordinator, uint64_t token, FileInfo* fileInfo,
									ArticleInfo* articleInfo, std::shared_ptr<ArticleWriter> writer,
									int articleIndex = 0)
	{
		queueCoordinator.m_outstanding[token] = {fileInfo, articleInfo, articleIndex, std::move(writer), nullptr};
	}

	static void Complete(QueueCoordinator& queueCoordinator, const network::nntp::ArticleResult& result)
	{
		queueCoordinator.OnArticleResult(result);
	}

	static std::future<void> CompleteOnExecutor(QueueCoordinator& queueCoordinator,
											  const network::nntp::ArticleResult& result)
	{
		auto done = std::make_shared<std::promise<void>>();
		std::future<void> future = done->get_future();
		auto stored = std::make_shared<network::nntp::ArticleResult>(result);
		boost::asio::post(queueCoordinator.m_executor,
						  [&queueCoordinator, stored, done]
						  {
							  queueCoordinator.OnArticleResult(*stored);
							  done->set_value();
						  });
		return future;
	}

	static std::future<int> PendingCompletionsLater(QueueCoordinator& queueCoordinator)
	{
		auto done = std::make_shared<std::promise<int>>();
		std::future<int> future = done->get_future();
		boost::asio::post(queueCoordinator.m_executor,
						  [&queueCoordinator, done] { done->set_value(queueCoordinator.m_pendingCompletions); });
		return future;
	}

	static void Post(QueueCoordinator& queueCoordinator, std::function<void()> fn)
	{
		boost::asio::post(queueCoordinator.m_executor, std::move(fn));
	}

	static void CloseWorkGate(QueueCoordinator& queueCoordinator) { queueCoordinator.m_work.CloseAndWait(); }

	static void SaveChanged(QueueCoordinator& queueCoordinator) { queueCoordinator.m_downloadQueue.SaveChanged(); }
	static bool TryBeginProgress(QueueCoordinator& queueCoordinator) { return queueCoordinator.m_progressGate.TryBegin(); }
	static void EndProgress(QueueCoordinator& queueCoordinator) { queueCoordinator.EndProgressCommit(); }

	static bool Next(QueueCoordinator& queueCoordinator, DownloadQueue* downloadQueue, FileInfo*& fileInfo,
					 ArticleInfo*& articleInfo, int& articleIndex)
	{
		return queueCoordinator.GetNextArticle(downloadQueue, fileInfo, articleInfo, articleIndex);
	}

	static bool WrittenOverlaps(QueueCoordinator& queueCoordinator, FileInfo* fileInfo, int64_t offset, int64_t size)
	{
		return queueCoordinator.GetArticleLog(fileInfo).written->Overlaps(offset, offset + size);
	}

	static int64_t MaxFileSize(QueueCoordinator& queueCoordinator, FileInfo* fileInfo)
	{
		return queueCoordinator.GetArticleLog(fileInfo).maxFileSize;
	}

	// Runs a handler on the executor and returns the thread that ran it.
	static std::thread::id ExecutorThreadId(QueueCoordinator& queueCoordinator)
	{
		std::promise<std::thread::id> threadId;
		std::future<std::thread::id> result = threadId.get_future();
		boost::asio::post(queueCoordinator.m_executor, [&threadId] { threadId.set_value(std::this_thread::get_id()); });
		return result.get();
	}
};

BOOST_AUTO_TEST_SUITE(QueueTest)

namespace
{

// Two-article file: the first article is the one under test, the second keeps the file open.
struct OneOfTwoArticles
{
	NzbInfo nzbInfo;
	FileInfo fileInfo;
	ArticleInfo* article = nullptr;

	OneOfTwoArticles()
	{
		nzbInfo.SetRemainingSize(200);
		fileInfo.SetNzbInfo(&nzbInfo);
		fileInfo.SetSize(200);
		fileInfo.SetActiveDownloads(1);
		fileInfo.GetArticles()->push_back(std::make_unique<ArticleInfo>());
		fileInfo.GetArticles()->push_back(std::make_unique<ArticleInfo>());
		article = fileInfo.GetArticles()->front().get();
		article->SetPartNumber(1);
		article->SetSize(100);
		article->SetSegmentSize(100);
		article->SetStatus(ArticleInfo::aiRunning);
		fileInfo.GetArticles()->back()->SetSize(100);
	}
};

// DownloadQueue is an interface; GetNextArticle only reads the queue.
struct TestDownloadQueue : DownloadQueue
{
	bool EditEntry(int, EEditAction, const char*) override { return false; }
	bool EditList(IdList*, NameList*, EMatchMode, EEditAction, const char*) override { return false; }
	void HistoryChanged() override {}
	void Save() override {}
	void SaveChanged() override {}
};

network::nntp::ArticleResult MakeResult(network::nntp::ArticleOutcome outcome, uint64_t token)
{
	network::nntp::ArticleResult result;
	result.fileId = 1;
	result.messageId = "msg@test";
	result.serverId = 0; // no server: StatMeter has no per-server slots without a configured ServerPool
	result.report.outcome = outcome;
	result.report.bytes = 100;
	result.token = token;
	return result;
}

} // namespace

// The queue runs on a real control executor, as in the daemon; NntpComponent has no servers here.
struct QueueFixture
{
	async::ExecutorPool control{1};
	async::ExecutorPool networkPool{1};
	network::NetworkComponent network{network::NetworkComponent::Config{.certCheck = false}, networkPool.Next()};
	network::nntp::NntpComponent nntp{
		networkPool, std::make_unique<network::nntp::DialConnectorFactory>(network.GetTlsContexts()), control.At(0)};
	async::ExecutorPool diskPool{1};
	disk::DiskComponent diskComponent{diskPool, 1};
	QueueCoordinator queue{control.At(0), nntp, diskComponent, diskComponent.Files()};
};

BOOST_AUTO_TEST_CASE(OkResultCompletesArticleAndReleasesToken)
{
	QueueFixture fixture;
	QueueCoordinator& queueCoordinator = fixture.queue;
	OneOfTwoArticles file;
	QueueCoordinatorTest::Track(queueCoordinator, 7, &file.fileInfo, file.article);

	QueueCoordinatorTest::Complete(queueCoordinator, MakeResult(network::nntp::ArticleOutcome::Ok, 7));

	BOOST_CHECK_EQUAL(QueueCoordinatorTest::OutstandingCount(queueCoordinator), 0);
	BOOST_CHECK(file.article->GetStatus() == ArticleInfo::aiFinished);
	BOOST_CHECK_EQUAL(file.fileInfo.GetSuccessSize(), 100);
	BOOST_CHECK_EQUAL(file.fileInfo.GetSuccessArticles(), 1);
	BOOST_CHECK_EQUAL(file.fileInfo.GetCompletedArticles(), 1);
	BOOST_CHECK_EQUAL(file.fileInfo.GetRemainingSize(), 100);
	BOOST_CHECK_EQUAL(file.fileInfo.GetActiveDownloads(), 0);
}

BOOST_AUTO_TEST_CASE(FailedResultCountsFailedArticle)
{
	QueueFixture fixture;
	QueueCoordinator& queueCoordinator = fixture.queue;
	OneOfTwoArticles file;
	QueueCoordinatorTest::Track(queueCoordinator, 8, &file.fileInfo, file.article);

	QueueCoordinatorTest::Complete(queueCoordinator, MakeResult(network::nntp::ArticleOutcome::Failed, 8));

	BOOST_CHECK_EQUAL(QueueCoordinatorTest::OutstandingCount(queueCoordinator), 0);
	BOOST_CHECK(file.article->GetStatus() == ArticleInfo::aiFailed);
	BOOST_CHECK_EQUAL(file.fileInfo.GetFailedSize(), 100);
	BOOST_CHECK_EQUAL(file.fileInfo.GetFailedArticles(), 1);
	BOOST_CHECK_EQUAL(file.fileInfo.GetActiveDownloads(), 0);
}

BOOST_AUTO_TEST_CASE(OkResultRecordsCommittedRangeForLaterJobs)
{
	QueueFixture fixture;
	QueueCoordinator& queueCoordinator = fixture.queue;
	OneOfTwoArticles file;
	QueueCoordinatorTest::Track(queueCoordinator, 11, &file.fileInfo, file.article);

	QueueCoordinatorTest::Complete(queueCoordinator, MakeResult(network::nntp::ArticleOutcome::Ok, 11));

	BOOST_CHECK(QueueCoordinatorTest::WrittenOverlaps(queueCoordinator, &file.fileInfo, 0, 100));
	BOOST_CHECK(!QueueCoordinatorTest::WrittenOverlaps(queueCoordinator, &file.fileInfo, 100, 100));
	BOOST_CHECK_EQUAL(QueueCoordinatorTest::MaxFileSize(queueCoordinator, &file.fileInfo), 200);
}

// A history reset makes the article download again: the ranges written by the first download must not block it.
BOOST_AUTO_TEST_CASE(ForgetArticleLogDropsWrittenRangesOfResetArticles)
{
	QueueFixture fixture;
	QueueCoordinator& queueCoordinator = fixture.queue;
	OneOfTwoArticles file;
	QueueCoordinatorTest::Track(queueCoordinator, 12, &file.fileInfo, file.article);
	QueueCoordinatorTest::Complete(queueCoordinator, MakeResult(network::nntp::ArticleOutcome::Ok, 12));
	BOOST_REQUIRE(QueueCoordinatorTest::WrittenOverlaps(queueCoordinator, &file.fileInfo, 0, 100));

	file.article->SetStatus(ArticleInfo::aiUndefined);
	queueCoordinator.ForgetArticleLog(file.fileInfo.GetId());

	BOOST_CHECK(!QueueCoordinatorTest::WrittenOverlaps(queueCoordinator, &file.fileInfo, 0, 100));
}

// The lane orders the attempts of one article; once the article is written, no attempt of it can come again.
BOOST_AUTO_TEST_CASE(OkResultReleasesDiskLane)
{
	QueueFixture fixture;
	QueueCoordinator& queueCoordinator = fixture.queue;
	OneOfTwoArticles file;
	file.article->SetDiskLane(std::make_shared<std::atomic<size_t>>(3));
	QueueCoordinatorTest::Track(queueCoordinator, 14, &file.fileInfo, file.article);

	QueueCoordinatorTest::Complete(queueCoordinator, MakeResult(network::nntp::ArticleOutcome::Ok, 14));

	BOOST_CHECK(file.article->GetDiskLane() == nullptr);
}

// A canceled attempt goes back to the queue and its retry must queue behind the dropped attempt's lane ops.
BOOST_AUTO_TEST_CASE(CanceledResultKeepsDiskLaneForRetry)
{
	QueueFixture fixture;
	QueueCoordinator& queueCoordinator = fixture.queue;
	OneOfTwoArticles file;
	std::shared_ptr<std::atomic<size_t>> lane = std::make_shared<std::atomic<size_t>>(3);
	file.article->SetDiskLane(lane);
	QueueCoordinatorTest::Track(queueCoordinator, 15, &file.fileInfo, file.article);

	QueueCoordinatorTest::Complete(queueCoordinator, MakeResult(network::nntp::ArticleOutcome::Canceled, 15));

	BOOST_CHECK(file.article->GetDiskLane() == lane);
}

// A canceled attempt hands the servers it failed on to the article, so the next job does not return to them.
BOOST_AUTO_TEST_CASE(CanceledResultKeepsTriedServers)
{
	QueueFixture fixture;
	QueueCoordinator& queueCoordinator = fixture.queue;
	OneOfTwoArticles file;
	QueueCoordinatorTest::Track(queueCoordinator, 16, &file.fileInfo, file.article);
	network::nntp::ArticleResult result = MakeResult(network::nntp::ArticleOutcome::Canceled, 16);
	result.triedServers = {2};

	QueueCoordinatorTest::Complete(queueCoordinator, result);

	BOOST_CHECK(file.article->GetTriedServers() == std::vector<int>({2}));
}

// Tried servers are stored only while there are some; an empty list reads back empty.
BOOST_AUTO_TEST_CASE(ArticleKeepsTriedServersUntilCleared)
{
	ArticleInfo article;
	article.SetTriedServers({1, 2});
	BOOST_CHECK(article.GetTriedServers() == std::vector<int>({1, 2}));
	article.SetTriedServers({});
	BOOST_CHECK(article.GetTriedServers().empty());
}

BOOST_AUTO_TEST_CASE(ResourceExhaustedResultRequeuesArticle)
{
	QueueFixture fixture;
	QueueCoordinator& queueCoordinator = fixture.queue;
	OneOfTwoArticles file;
	QueueCoordinatorTest::Track(queueCoordinator, 12, &file.fileInfo, file.article);
	network::nntp::ArticleResult result = MakeResult(network::nntp::ArticleOutcome::Failed, 12);
	result.report.error = network::Error::ResourceExhausted;

	QueueCoordinatorTest::Complete(queueCoordinator, result);

	BOOST_CHECK_EQUAL(QueueCoordinatorTest::OutstandingCount(queueCoordinator), 0);
	BOOST_CHECK(file.article->GetStatus() == ArticleInfo::aiUndefined);
	BOOST_CHECK_EQUAL(file.fileInfo.GetFailedArticles(), 0);
	BOOST_CHECK_EQUAL(file.fileInfo.GetCompletedArticles(), 0);
	BOOST_CHECK_EQUAL(file.fileInfo.GetRemainingSize(), 200);
}

// Only a failed article is retried on out-of-memory: a pending one would otherwise be requeued without end.
BOOST_AUTO_TEST_CASE(PendingResourceExhaustedResultFailsArticle)
{
	QueueFixture fixture;
	QueueCoordinator& queueCoordinator = fixture.queue;
	OneOfTwoArticles file;
	QueueCoordinatorTest::Track(queueCoordinator, 13, &file.fileInfo, file.article);
	network::nntp::ArticleResult result = MakeResult(network::nntp::ArticleOutcome::Pending, 13);
	result.report.error = network::Error::ResourceExhausted;

	QueueCoordinatorTest::Complete(queueCoordinator, result);

	BOOST_CHECK_EQUAL(QueueCoordinatorTest::OutstandingCount(queueCoordinator), 0);
	BOOST_CHECK(file.article->GetStatus() == ArticleInfo::aiFailed);
	BOOST_CHECK_EQUAL(file.fileInfo.GetFailedArticles(), 1);
}

// A full disk is not the article's fault: it goes back to the queue and downloading stops until the user resumes.
BOOST_AUTO_TEST_CASE(DiskWriteFailedResultRequeuesArticleAndPausesDownload)
{
	QueueFixture fixture;
	QueueCoordinator& queueCoordinator = fixture.queue;
	OneOfTwoArticles file;
	QueueCoordinatorTest::Track(queueCoordinator, 18, &file.fileInfo, file.article);
	network::nntp::ArticleResult result = MakeResult(network::nntp::ArticleOutcome::Failed, 18);
	result.report.error = network::Error::DiskWriteFailed;

	QueueCoordinatorTest::Complete(queueCoordinator, result);

	BOOST_CHECK(file.article->GetStatus() == ArticleInfo::aiUndefined);
	BOOST_CHECK_EQUAL(file.fileInfo.GetFailedArticles(), 0);
	BOOST_CHECK_EQUAL(file.fileInfo.GetCompletedArticles(), 0);
	BOOST_CHECK(g_WorkState->GetPauseDownload());
	g_WorkState->SetPauseDownload(false);
}

// Every server that answered is counted, so a miss on the primary shows even when a backup had the article.
BOOST_AUTO_TEST_CASE(ResultAttemptsCountForEveryServer)
{
	ServerPool pool;
	for (int id = 1; id <= 2; id++)
	{
		pool.AddServer(std::make_unique<NewsServer>(id, true, "server", "example.com", 563, 0, 0, "", "", false, false,
			nullptr, 1, 0, 0, 0, false, Options::cvStrict, 0));
	}
	ServerPool* previousPool = std::exchange(g_ServerPool, &pool);
	StatMeter statMeter;
	statMeter.Init();
	StatMeter* previousMeter = std::exchange(g_StatMeter, &statMeter);
	{
		QueueFixture fixture;
		QueueCoordinator& queueCoordinator = fixture.queue;
		OneOfTwoArticles file;
		QueueCoordinatorTest::Track(queueCoordinator, 19, &file.fileInfo, file.article);
		network::nntp::ArticleResult result = MakeResult(network::nntp::ArticleOutcome::Ok, 19);
		result.serverId = 2;
		result.attempts = {{1, false}, {2, true}};

		QueueCoordinatorTest::Complete(queueCoordinator, result);

		std::string counted;
		for (ServerStat& stat : *file.fileInfo.GetServerStats())
		{
			counted += std::to_string(stat.GetServerId()) + ":" + std::to_string(stat.GetSuccessArticles()) + "/" +
				std::to_string(stat.GetFailedArticles()) + " ";
		}
		BOOST_CHECK_EQUAL(counted, "1:0/1 2:1/0 ");
		BOOST_CHECK_EQUAL(file.nzbInfo.GetDownloadedSize(), 100);
	}
	g_StatMeter = previousMeter;
	g_ServerPool = previousPool;
}

BOOST_AUTO_TEST_CASE(CanceledResultRequeuesArticle)
{
	QueueFixture fixture;
	QueueCoordinator& queueCoordinator = fixture.queue;
	OneOfTwoArticles file;
	QueueCoordinatorTest::Track(queueCoordinator, 9, &file.fileInfo, file.article);
	file.fileInfo.SetFirstUndefinedArticle(1);

	QueueCoordinatorTest::Complete(queueCoordinator, MakeResult(network::nntp::ArticleOutcome::Canceled, 9));

	BOOST_CHECK_EQUAL(QueueCoordinatorTest::OutstandingCount(queueCoordinator), 0);
	BOOST_CHECK(file.article->GetStatus() == ArticleInfo::aiUndefined);
	BOOST_CHECK_EQUAL(file.fileInfo.GetFirstUndefinedArticle(), 0);
	BOOST_CHECK_EQUAL(file.fileInfo.GetCompletedArticles(), 0);
	BOOST_CHECK_EQUAL(file.fileInfo.GetRemainingSize(), 200);
	BOOST_CHECK_EQUAL(file.fileInfo.GetActiveDownloads(), 0);
}

// Boot config changes WorkState before the NNTP component exists; the queue must not dereference it.
BOOST_AUTO_TEST_CASE(WorkStateChangeBeforeComponentIsIgnored)
{
	QueueFixture fixture;
	QueueCoordinator& queueCoordinator = fixture.queue;

	const int speedLimit = g_WorkState->GetSpeedLimit();
	g_WorkState->SetSpeedLimit(1024);
	g_WorkState->SetSpeedLimit(speedLimit);
}

// Stop() drains the outstanding articles; with none, it must return at once and stay idempotent.
BOOST_AUTO_TEST_CASE(QueueCoordinator_StopWithoutDownloadsReturnsAndIsIdempotent)
{
	QueueFixture fixture;
	fixture.queue.Stop();
	fixture.queue.Stop();
	BOOST_CHECK(fixture.queue.IsStopped());
}

// A scan resumes at the first article not started yet instead of walking the finished prefix on every Pump.
BOOST_AUTO_TEST_CASE(GetNextArticleResumesAtCursor)
{
	QueueFixture fixture;
	TestDownloadQueue downloadQueue;

	auto nzbInfo = std::make_unique<NzbInfo>();
	nzbInfo->SetRemainingSize(300);
	auto fileInfo = std::make_unique<FileInfo>();
	fileInfo->SetNzbInfo(nzbInfo.get());
	fileInfo->SetSize(300);
	fileInfo->SetFilenameConfirmed(true);
	for (int i = 0; i < 3; i++)
	{
		fileInfo->GetArticles()->push_back(std::make_unique<ArticleInfo>());
		fileInfo->GetArticles()->back()->SetPartNumber(i + 1);
		fileInfo->GetArticles()->back()->SetSize(100);
	}
	FileInfo* file = fileInfo.get();
	nzbInfo->GetFileList()->Add(std::move(fileInfo));
	downloadQueue.GetQueue()->Add(std::move(nzbInfo));

	FileInfo* pickedFile = nullptr;
	ArticleInfo* pickedArticle = nullptr;
	int index = -1;

	file->GetArticles()->at(0)->SetStatus(ArticleInfo::aiFinished);
	file->SetFirstUndefinedArticle(1);
	BOOST_REQUIRE(QueueCoordinatorTest::Next(fixture.queue, &downloadQueue, pickedFile, pickedArticle, index));
	BOOST_CHECK(pickedFile == file);
	BOOST_CHECK(pickedArticle == file->GetArticles()->at(1).get());
	BOOST_CHECK_EQUAL(index, 1);
	BOOST_CHECK_EQUAL(file->GetFirstUndefinedArticle(), 1);

	// a started article is skipped by the next scan
	file->GetArticles()->at(1)->SetStatus(ArticleInfo::aiRunning);
	BOOST_REQUIRE(QueueCoordinatorTest::Next(fixture.queue, &downloadQueue, pickedFile, pickedArticle, index));
	BOOST_CHECK(pickedArticle == file->GetArticles()->at(2).get());
	BOOST_CHECK_EQUAL(index, 2);

	// nothing left: the cursor stops at the end and the finished prefix is not scanned again
	file->GetArticles()->at(2)->SetStatus(ArticleInfo::aiFinished);
	BOOST_CHECK(!QueueCoordinatorTest::Next(fixture.queue, &downloadQueue, pickedFile, pickedArticle, index));
	BOOST_CHECK_EQUAL(file->GetFirstUndefinedArticle(), 3);
}

namespace
{

NzbInfo* AddNzb(DownloadQueue& downloadQueue, int priority)
{
	auto nzbInfo = std::make_unique<NzbInfo>();
	nzbInfo->SetPriority(priority);
	NzbInfo* result = nzbInfo.get();
	downloadQueue.GetQueue()->Add(std::move(nzbInfo));
	return result;
}

FileInfo* AddFile(NzbInfo* nzbInfo, int articleCount)
{
	auto fileInfo = std::make_unique<FileInfo>();
	fileInfo->SetNzbInfo(nzbInfo);
	fileInfo->SetSize(100 * articleCount);
	fileInfo->SetFilenameConfirmed(true);
	for (int i = 0; i < articleCount; i++)
	{
		fileInfo->GetArticles()->push_back(std::make_unique<ArticleInfo>());
		fileInfo->GetArticles()->back()->SetPartNumber(i + 1);
		fileInfo->GetArticles()->back()->SetSize(100);
	}
	FileInfo* result = fileInfo.get();
	nzbInfo->GetFileList()->Add(std::move(fileInfo));
	return result;
}

// Returns the file of the next article, or nullptr when the scan finds nothing.
FileInfo* NextFile(QueueFixture& fixture, TestDownloadQueue& downloadQueue, int& index)
{
	FileInfo* fileInfo = nullptr;
	ArticleInfo* articleInfo = nullptr;
	QueueCoordinatorTest::Next(fixture.queue, &downloadQueue, fileInfo, articleInfo, index);
	return fileInfo;
}

} // namespace

// Scheduling order is pinned before the scan changes: ExtraPriority beats NZB priority, NZB priority beats file order.
BOOST_AUTO_TEST_CASE(GetNextArticleRanksExtraPriorityFileFirst)
{
	QueueFixture fixture;
	TestDownloadQueue downloadQueue;
	NzbInfo* highNzb = AddNzb(downloadQueue, 100);
	NzbInfo* lowNzb = AddNzb(downloadQueue, 0);
	AddFile(highNzb, 1);
	FileInfo* extraFile = AddFile(lowNzb, 1);
	extraFile->SetExtraPriority(true);

	int index = -1;
	BOOST_CHECK(NextFile(fixture, downloadQueue, index) == extraFile);
	BOOST_CHECK_EQUAL(index, 0);
}

BOOST_AUTO_TEST_CASE(GetNextArticleRanksForcePriorityNzbBeforeExtraPriorityFile)
{
	QueueFixture fixture;
	TestDownloadQueue downloadQueue;
	FileInfo* forcedFile = AddFile(AddNzb(downloadQueue, NzbInfo::FORCE_PRIORITY), 1);
	FileInfo* extraFile = AddFile(AddNzb(downloadQueue, 0), 1);
	extraFile->SetExtraPriority(true);

	int index = -1;
	BOOST_CHECK(NextFile(fixture, downloadQueue, index) == forcedFile);
}

BOOST_AUTO_TEST_CASE(GetNextArticleRanksNzbPriorityBeforeFileOrder)
{
	QueueFixture fixture;
	TestDownloadQueue downloadQueue;
	NzbInfo* lowNzb = AddNzb(downloadQueue, 0);
	NzbInfo* highNzb = AddNzb(downloadQueue, 10);
	AddFile(lowNzb, 1);
	FileInfo* highFile = AddFile(highNzb, 1);

	int index = -1;
	BOOST_CHECK(NextFile(fixture, downloadQueue, index) == highFile);
}

BOOST_AUTO_TEST_CASE(GetNextArticleTakesFilesInListOrderSkippingPaused)
{
	QueueFixture fixture;
	TestDownloadQueue downloadQueue;
	NzbInfo* nzbInfo = AddNzb(downloadQueue, 0);
	FileInfo* first = AddFile(nzbInfo, 1);
	FileInfo* second = AddFile(nzbInfo, 1);

	int index = -1;
	BOOST_CHECK(NextFile(fixture, downloadQueue, index) == first);
	first->SetPaused(true);
	BOOST_CHECK(NextFile(fixture, downloadQueue, index) == second);
}

BOOST_AUTO_TEST_CASE(GetNextArticleSkipsDeletedFile)
{
	QueueFixture fixture;
	TestDownloadQueue downloadQueue;
	NzbInfo* nzbInfo = AddNzb(downloadQueue, 0);
	FileInfo* deleted = AddFile(nzbInfo, 1);
	FileInfo* kept = AddFile(nzbInfo, 1);
	deleted->SetDeleted(true);

	int index = -1;
	BOOST_CHECK(NextFile(fixture, downloadQueue, index) == kept);
}

// Exhausted files ahead of the chosen one are passed over and their cursors are moved to the end.
BOOST_AUTO_TEST_CASE(GetNextArticleSkipsExhaustedFilesAheadOfUndefinedOne)
{
	QueueFixture fixture;
	TestDownloadQueue downloadQueue;
	NzbInfo* nzbInfo = AddNzb(downloadQueue, 0);
	FileInfo* exhausted = AddFile(nzbInfo, 1);
	exhausted->GetArticles()->front()->SetStatus(ArticleInfo::aiFinished);
	FileInfo* undefined = AddFile(nzbInfo, 1);

	int index = -1;
	BOOST_CHECK(NextFile(fixture, downloadQueue, index) == undefined);
	BOOST_CHECK_EQUAL(index, 0);
	BOOST_CHECK_EQUAL(exhausted->GetFirstUndefinedArticle(), 1);
}

// Pause holds back normal NZBs; a forced NZB still downloads.
BOOST_AUTO_TEST_CASE(GetNextArticlePicksForcePriorityNzbWhilePaused)
{
	QueueFixture fixture;
	// a WorkState change wakes the queue; closing the executor first keeps that pump from racing the direct scan
	fixture.queue.Stop();
	TestDownloadQueue downloadQueue;
	NzbInfo* normalNzb = AddNzb(downloadQueue, 0);
	AddFile(normalNzb, 1);
	NzbInfo* forcedNzb = AddNzb(downloadQueue, NzbInfo::FORCE_PRIORITY);
	FileInfo* forcedFile = AddFile(forcedNzb, 1);

	g_WorkState->SetPauseDownload(true);
	int index = -1;
	FileInfo* picked = NextFile(fixture, downloadQueue, index);
	g_WorkState->SetPauseDownload(false);

	BOOST_CHECK(picked == forcedFile);
}

// A higher NZB whose only article is in flight leaves the other connections to a lower NZB.
BOOST_AUTO_TEST_CASE(LowerFileStartsWhileHigherNzbHasOnlyArticlesInFlight)
{
	QueueFixture fixture;
	fixture.queue.Stop();
	TestDownloadQueue downloadQueue;
	FileInfo* lowFile = AddFile(AddNzb(downloadQueue, 0), 1);
	FileInfo* highFile = AddFile(AddNzb(downloadQueue, NzbInfo::FORCE_PRIORITY - 1), 1);
	highFile->GetArticles()->front()->SetStatus(ArticleInfo::aiRunning);
	highFile->SetActiveDownloads(1);

	int index = -1;
	BOOST_CHECK(NextFile(fixture, downloadQueue, index) == lowFile);
}

// A forced NZB whose only article is in flight leads: the waiting file of a lower NZB starts nothing.
BOOST_AUTO_TEST_CASE(LowerFileStartsNothingWhileForcedBatchInFlight)
{
	QueueFixture fixture;
	fixture.queue.Stop();
	TestDownloadQueue downloadQueue;
	AddFile(AddNzb(downloadQueue, 0), 1);
	NzbInfo* forcedNzb = AddNzb(downloadQueue, NzbInfo::FORCE_PRIORITY);
	FileInfo* forcedFile = AddFile(forcedNzb, 1);
	forcedFile->GetArticles()->front()->SetStatus(ArticleInfo::aiRunning);
	forcedFile->SetActiveDownloads(1);

	int index = -1;
	BOOST_CHECK(NextFile(fixture, downloadQueue, index) == nullptr);
}

// As long as the higher NZB has a waiting article, that one is served first: priorities still decide the order.
BOOST_AUTO_TEST_CASE(HigherNzbIsServedFirstWhileItHasWaitingArticles)
{
	QueueFixture fixture;
	fixture.queue.Stop();
	TestDownloadQueue downloadQueue;
	AddFile(AddNzb(downloadQueue, 0), 1);
	FileInfo* highFile = AddFile(AddNzb(downloadQueue, 50), 2);
	highFile->GetArticles()->front()->SetStatus(ArticleInfo::aiRunning);
	highFile->SetActiveDownloads(1);

	int index = -1;
	BOOST_CHECK(NextFile(fixture, downloadQueue, index) == highFile);
	BOOST_CHECK_EQUAL(index, 1);
}

// Equal priority keeps the tail fill: a file whose articles are all in flight does not hold back the next file.
BOOST_AUTO_TEST_CASE(EqualPriorityTailFillStartsSecondFile)
{
	QueueFixture fixture;
	fixture.queue.Stop();
	TestDownloadQueue downloadQueue;
	NzbInfo* nzbInfo = AddNzb(downloadQueue, 0);
	FileInfo* inFlight = AddFile(nzbInfo, 1);
	inFlight->GetArticles()->front()->SetStatus(ArticleInfo::aiRunning);
	inFlight->SetActiveDownloads(1);
	FileInfo* waiting = AddFile(nzbInfo, 1);

	int index = -1;
	BOOST_CHECK(NextFile(fixture, downloadQueue, index) == waiting);
}

// A busy NZB holds back a waiting file of a lower NZB, not the other way round: equal NZB priority is not a lower NZB.
BOOST_AUTO_TEST_CASE(EqualPriorityNzbStartsWhileOtherNzbBusy)
{
	QueueFixture fixture;
	fixture.queue.Stop();
	TestDownloadQueue downloadQueue;
	FileInfo* busy = AddFile(AddNzb(downloadQueue, 0), 1);
	busy->GetArticles()->front()->SetStatus(ArticleInfo::aiRunning);
	busy->SetActiveDownloads(1);
	FileInfo* waiting = AddFile(AddNzb(downloadQueue, 0), 1);

	int index = -1;
	BOOST_CHECK(NextFile(fixture, downloadQueue, index) == waiting);
}

// A forced batch that has failed for good releases the lower file: the article is no longer in flight.
BOOST_AUTO_TEST_CASE(StalledLeaderReleasesLowerFile)
{
	QueueFixture fixture;
	fixture.queue.Stop();
	TestDownloadQueue downloadQueue;
	AddFile(AddNzb(downloadQueue, 0), 1);
	NzbInfo* forcedNzb = AddNzb(downloadQueue, NzbInfo::FORCE_PRIORITY);
	FileInfo* forcedFile = AddFile(forcedNzb, 1);
	forcedFile->GetArticles()->front()->SetStatus(ArticleInfo::aiRunning);
	forcedFile->SetActiveDownloads(1);
	int index = -1;
	BOOST_REQUIRE(NextFile(fixture, downloadQueue, index) == nullptr);

	forcedFile->GetArticles()->front()->SetStatus(ArticleInfo::aiFailed);
	forcedFile->SetActiveDownloads(0);
	BOOST_CHECK(NextFile(fixture, downloadQueue, index) != nullptr);
}

// Force overrides ExtraPriority too: a lower NZB's extra-priority file waits for the forced batch in flight.
BOOST_AUTO_TEST_CASE(ExtraPriorityFileOfLowerNzbWaitsForForcedBatch)
{
	QueueFixture fixture;
	fixture.queue.Stop();
	TestDownloadQueue downloadQueue;
	NzbInfo* forcedNzb = AddNzb(downloadQueue, NzbInfo::FORCE_PRIORITY);
	FileInfo* forcedFile = AddFile(forcedNzb, 1);
	forcedFile->GetArticles()->front()->SetStatus(ArticleInfo::aiRunning);
	forcedFile->SetActiveDownloads(1);
	FileInfo* extraFile = AddFile(AddNzb(downloadQueue, 0), 1);
	extraFile->SetExtraPriority(true);

	int index = -1;
	BOOST_CHECK(NextFile(fixture, downloadQueue, index) == nullptr);

	forcedFile->GetArticles()->front()->SetStatus(ArticleInfo::aiFailed);
	forcedFile->SetActiveDownloads(0);
	BOOST_CHECK(NextFile(fixture, downloadQueue, index) == extraFile);
}

// Pause holds the normal NZB even while a forced one is in flight, so nothing is picked.
BOOST_AUTO_TEST_CASE(PausedQueueWithForcedBatchInFlightPicksNothingNormal)
{
	QueueFixture fixture;
	fixture.queue.Stop();
	TestDownloadQueue downloadQueue;
	AddFile(AddNzb(downloadQueue, 0), 1);
	NzbInfo* forcedNzb = AddNzb(downloadQueue, NzbInfo::FORCE_PRIORITY);
	FileInfo* forcedFile = AddFile(forcedNzb, 1);
	forcedFile->GetArticles()->front()->SetStatus(ArticleInfo::aiRunning);
	forcedFile->SetActiveDownloads(1);

	g_WorkState->SetPauseDownload(true);
	int index = -1;
	FileInfo* picked = NextFile(fixture, downloadQueue, index);
	g_WorkState->SetPauseDownload(false);

	BOOST_CHECK(picked == nullptr);
}

// A file found exhausted in one scan is scanned again once an article goes back to the queue.
BOOST_AUTO_TEST_CASE(GetNextArticleRescansFileWhenArticleReturnsToQueue)
{
	QueueFixture fixture;
	TestDownloadQueue downloadQueue;
	NzbInfo* nzbInfo = AddNzb(downloadQueue, 0);
	FileInfo* file = AddFile(nzbInfo, 1);
	file->GetArticles()->front()->SetStatus(ArticleInfo::aiFinished);

	int index = -1;
	BOOST_CHECK(NextFile(fixture, downloadQueue, index) == nullptr);

	file->GetArticles()->front()->SetStatus(ArticleInfo::aiUndefined);
	file->SetFirstUndefinedArticle(0);
	BOOST_CHECK(NextFile(fixture, downloadQueue, index) == file);
	BOOST_CHECK_EQUAL(index, 0);
}

// Many exhausted files in front: the scan must still land on the first undefined one.
BOOST_AUTO_TEST_CASE(GetNextArticleFindsFirstUndefinedAfterThousandExhaustedFiles)
{
	QueueFixture fixture;
	TestDownloadQueue downloadQueue;
	NzbInfo* nzbInfo = AddNzb(downloadQueue, 0);
	for (int i = 0; i < 1000; i++)
	{
		AddFile(nzbInfo, 1)->GetArticles()->front()->SetStatus(ArticleInfo::aiFinished);
	}
	FileInfo* wanted = AddFile(nzbInfo, 1);
	for (int i = 0; i < 1000; i++)
	{
		AddFile(nzbInfo, 1)->GetArticles()->front()->SetStatus(ArticleInfo::aiFinished);
	}

	int index = -1;
	BOOST_CHECK(NextFile(fixture, downloadQueue, index) == wanted);
}

namespace
{

// The pump runs on the executor; reading under the queue guard sees its writes. True when the result was drained.
bool WaitForOutstandingEmpty(QueueCoordinator& queueCoordinator, std::chrono::milliseconds timeout)
{
	const auto deadline = std::chrono::steady_clock::now() + timeout;
	while (std::chrono::steady_clock::now() < deadline)
	{
		{
			GuardedDownloadQueue downloadQueue = DownloadQueue::Guard();
			if (QueueCoordinatorTest::OutstandingCount(queueCoordinator) == 0)
			{
				return true;
			}
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
	return false;
}

} // namespace

// Without Start() no tick is armed: the result can be drained only by the wakeup of its push, so a lost wakeup times out.
BOOST_AUTO_TEST_CASE(PushedResultIsDrainedByWakeupWithoutTick)
{
	QueueFixture fixture;
	OneOfTwoArticles file;
	QueueCoordinatorTest::Track(fixture.queue, 21, &file.fileInfo, file.article);

	fixture.nntp.Completions().Push(MakeResult(network::nntp::ArticleOutcome::Ok, 21));

	BOOST_CHECK(WaitForOutstandingEmpty(fixture.queue, std::chrono::seconds(2)));
	GuardedDownloadQueue downloadQueue = DownloadQueue::Guard();
	BOOST_CHECK(file.article->GetStatus() == ArticleInfo::aiFinished);
}

namespace
{

// A usable server that never answers: every dial is refused, so a submitted article stays in the network queue. The
// pump starts nothing without a usable server, so a test that needs the queue to hold articles configures this one.
network::nntp::NntpComponentConfig HoldingServerConfig(size_t submitCapacity)
{
	network::nntp::ServerConfig server;
	server.view.id = 0;
	server.view.level = 0;
	server.connect.host = "127.0.0.1";
	server.connect.port = 1;
	server.connect.tls = false;
	server.connect.timeout = std::chrono::seconds(1);
	server.maxConnections = 1;
	network::nntp::NntpComponentConfig config;
	config.submitCapacity = submitCapacity;
	config.servers = {server};
	config.sinkFactory = [](const network::nntp::ArticleJob&) { return std::unique_ptr<network::nntp::ArticleSink>(); };
	return config;
}

} // namespace

namespace
{

// Options and the temporary pause for a test that runs the pump. Both are restored and the directory removed when the
// test ends, also when a check fails.
class PumpingSetup
{
public:
	explicit PumpingSetup(const char* extraOptions = "")
		: m_root(fs::temp_directory_path() /
				 ("nzbget-queue-order-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())))
	{
		fs::create_directories(m_root / "inter");
		const fs::path config = m_root / "nzbget.conf";
		{
			std::ofstream out(config);
			out << "MainDir=" << m_root.string() << "\n"
				<< "DestDir=" << (m_root / "dst").string() << "\n"
				<< "InterDir=" << (m_root / "inter").string() << "\n"
				<< "TempDir=" << (m_root / "tmp").string() << "\n"
				<< "QueueDir=" << (m_root / "queue").string() << "\n"
				<< "NzbDir=" << (m_root / "nzb").string() << "\n"
				<< "ScriptDir=" << (m_root / "scripts").string() << "\n"
				<< "DirectWrite=no\nArticleCache=0\nDirectRename=no\nDupeCheck=no\n"
				<< extraOptions;
		}
		// The Options constructor makes itself g_Options and its destructor clears it, so the previous one is saved first.
		m_previousOptions = g_Options;
		m_options = std::make_unique<Options>("nzbget", config.string().c_str(), true, nullptr, nullptr);
		// The pump starts nothing under a temporary pause, which WorkState has until the daemon starts.
		m_previousTempPause = g_WorkState->GetTempPauseDownload();
		g_WorkState->SetTempPauseDownload(false);
	}

	~PumpingSetup()
	{
		g_WorkState->SetTempPauseDownload(m_previousTempPause);
		m_options.reset();
		g_Options = m_previousOptions;
		std::error_code ec;
		fs::remove_all(m_root, ec);
	}

	const fs::path& Root() const { return m_root; }

	PumpingSetup(const PumpingSetup&) = delete;
	PumpingSetup& operator=(const PumpingSetup&) = delete;

private:
	fs::path m_root;
	std::unique_ptr<Options> m_options;
	Options* m_previousOptions = nullptr;
	bool m_previousTempPause = false;
};

// A file with articles that have message ids, so that the pump can start them.
FileInfo* AddStartableFile(NzbInfo* nzbInfo, int articleCount, const char* name)
{
	FileInfo* fileInfo = AddFile(nzbInfo, articleCount);
	fileInfo->SetFilename(name);
	for (int i = 0; i < articleCount; i++)
	{
		const std::string messageId = std::string(name) + std::to_string(i) + "@test";
		fileInfo->GetArticles()->at(i)->SetMessageId(messageId.c_str());
	}
	return fileInfo;
}

} // namespace

// Direct rename reads the first article of every file whose name is not confirmed yet, paused par-files included: the
// hash of that article is what lets the loader unpause the pars. Skipping a paused file here would stop the rename.
BOOST_AUTO_TEST_CASE(DirectRenameReadsFirstArticleOfPausedParFile)
{
	PumpingSetup setup("DirectRename=yes\n");
	QueueFixture fixture;
	TestDownloadQueue downloadQueue;
	NzbInfo* nzbInfo = AddNzb(downloadQueue, 0);
	FileInfo* pausedPar = AddStartableFile(nzbInfo, 2, "paused.par2");
	pausedPar->SetFilenameConfirmed(false);
	pausedPar->SetParFile(true);
	pausedPar->SetPaused(true);
	AddStartableFile(nzbInfo, 2, "data.bin");

	FileInfo* fileInfo = nullptr;
	ArticleInfo* articleInfo = nullptr;
	int articleIndex = -1;
	QueueCoordinatorTest::Next(fixture.queue, &downloadQueue, fileInfo, articleInfo, articleIndex);
	BOOST_CHECK(fileInfo == pausedPar);
}

// Order matrix: each edit that changes who is served next re-applies the order, so the articles the new order no
// longer serves leave the network queue and the new leader's article takes the slot.

namespace
{

// Records the queue aspects published while it is attached.
class AspectRecorder : public Observer
{
public:
	std::vector<DownloadQueue::Aspect> aspects;

protected:
	void Update(Subject*, void* aspect) override { aspects.push_back(*static_cast<DownloadQueue::Aspect*>(aspect)); }
};

// Finishes the article of a paused par-file that was downloading with the given outcome, while the group has another
// downloader if otherDownloaders is set, and returns the aspects published for the group.
std::vector<DownloadQueue::Aspect> ReleaseParDownloader(QueueFixture& fixture, bool otherDownloaders,
	network::nntp::ArticleOutcome outcome)
{
	AspectRecorder recorder;
	NzbInfo* nzbInfo = nullptr;
	{
		GuardedDownloadQueue guard = DownloadQueue::Guard();
		DownloadQueue* downloadQueue = guard;
		nzbInfo = AddNzb(*downloadQueue, 0);
		FileInfo* parFile = AddFile(nzbInfo, 2);
		parFile->SetParFile(true);
		parFile->SetRemainingSize(200);
		nzbInfo->SetRemainingSize(200);
		parFile->SetPaused(true);
		parFile->SetActiveDownloads(1);
		nzbInfo->SetActiveDownloads(otherDownloaders ? 2 : 1);
		ArticleInfo* article = parFile->GetArticles()->front().get();
		article->SetStatus(ArticleInfo::aiRunning);
		QueueCoordinatorTest::Track(fixture.queue, 41, parFile, article, 0);
		downloadQueue->Attach(&recorder);
	}

	QueueCoordinatorTest::Complete(fixture.queue, MakeResult(outcome, 41));

	GuardedDownloadQueue guard = DownloadQueue::Guard();
	DownloadQueue* downloadQueue = guard;
	downloadQueue->Detach(&recorder);
	std::vector<DownloadQueue::Aspect> published;
	for (const DownloadQueue::Aspect& aspect : recorder.aspects)
	{
		if (aspect.nzbInfo == nzbInfo)
		{
			published.push_back(aspect);
		}
	}
	BOOST_CHECK_EQUAL(nzbInfo->GetActiveDownloads(), otherDownloaders ? 1 : 0);
	downloadQueue->GetQueue()->Remove(nzbInfo);
	return published;
}

} // namespace

// A group whose data is done and whose only file left is a paused par-file completes when its last downloader is
// released without finishing its file. Nothing else publishes after that release, so the completion must be published
// here, or the group waits in the queue forever.
BOOST_AUTO_TEST_CASE(ReleasedLastDownloaderOfPausedParPublishesNzbCompletion)
{
	QueueFixture fixture;
	const std::vector<DownloadQueue::Aspect> published =
		ReleaseParDownloader(fixture, false, network::nntp::ArticleOutcome::Canceled);
	BOOST_REQUIRE_EQUAL(published.size(), 1U);
	BOOST_CHECK(published.front().action == DownloadQueue::eaNzbDownloadsEnded);
	BOOST_CHECK(published.front().fileInfo == nullptr);
}

// A paused par-file article that finishes normally releases the group the same way. The fixture has no network queue
// behind the article, so this does not show that the article finishes without CancelFile: see the NntpComponent
// held-file tests for that.
BOOST_AUTO_TEST_CASE(PausedParArticleFinishingNormallyPublishesNzbCompletion)
{
	QueueFixture fixture;
	const std::vector<DownloadQueue::Aspect> published =
		ReleaseParDownloader(fixture, false, network::nntp::ArticleOutcome::Ok);
	BOOST_REQUIRE_EQUAL(published.size(), 1U);
	BOOST_CHECK(published.front().action == DownloadQueue::eaNzbDownloadsEnded);
	BOOST_CHECK(published.front().fileInfo == nullptr);
}

// While another downloader of the group still runs, the group is not complete yet: nothing is published.
BOOST_AUTO_TEST_CASE(ReleasedDownloaderWithOthersRunningPublishesNothing)
{
	QueueFixture fixture;
	BOOST_CHECK(ReleaseParDownloader(fixture, true, network::nntp::ArticleOutcome::Canceled).empty());
}

namespace
{

} // namespace

namespace
{

template <typename T>
bool ReadyWithin(std::future<T>& future, std::chrono::milliseconds timeout)
{
	return future.wait_for(timeout) == std::future_status::ready;
}

template <typename T>
bool ReadyWithin(std::future<T>&& future, std::chrono::milliseconds timeout)
{
	return future.wait_for(timeout) == std::future_status::ready;
}

bool WaitForPendingCompletions(QueueCoordinator& queueCoordinator, int expected, std::chrono::milliseconds timeout)
{
	const auto deadline = std::chrono::steady_clock::now() + timeout;
	while (std::chrono::steady_clock::now() < deadline)
	{
		std::future<int> pending = QueueCoordinatorTest::PendingCompletionsLater(queueCoordinator);
		if (ReadyWithin(pending, std::chrono::milliseconds(100)) && pending.get() == expected)
		{
			return true;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
	return false;
}

bool HasNzbMessage(NzbInfo& nzbInfo, Message::EKind kind, std::string_view text)
{
	for (Message& message : nzbInfo.GuardCachedMessages())
	{
		if (message.GetKind() == kind && std::string_view(message.GetText()).find(text) != std::string_view::npos)
		{
			return true;
		}
	}
	return false;
}

void FillDiskLane(disk::DiskComponent& disk, size_t lane)
{
	while (disk.TrySend(lane, [] {}))
	{
	}
}

// Holds a disk lane's consumer in an op until Release().
class BusyDiskLane
{
public:
	BusyDiskLane(disk::DiskComponent& disk, size_t lane) : m_release(std::make_shared<std::promise<void>>())
	{
		auto started = std::make_shared<std::promise<void>>();
		std::future<void> running = started->get_future();
		std::shared_future<void> gate = m_release->get_future().share();
		BOOST_REQUIRE(disk.TrySend(lane,
								   [started, gate]
								   {
									   started->set_value();
									   gate.wait();
								   }));
		BOOST_REQUIRE(ReadyWithin(running, std::chrono::seconds(2)));
	}
	~BusyDiskLane() { Release(); }

	void Release()
	{
		if (!m_released.exchange(true))
		{
			m_release->set_value();
		}
	}

private:
	std::shared_ptr<std::promise<void>> m_release;
	std::atomic<bool> m_released{false};
};

struct ArticleCacheGuard
{
	explicit ArticleCacheGuard(ArticleCache& cache) : previous(g_ArticleCache) { g_ArticleCache = &cache; }
	ArticleCache* previous;
	~ArticleCacheGuard() { g_ArticleCache = previous; }
};

class QueueObserverAttachment
{
public:
	explicit QueueObserverAttachment(Observer& observer) : m_observer(observer)
	{
		GuardedDownloadQueue queue = DownloadQueue::Guard();
		queue->Attach(&m_observer);
	}
	~QueueObserverAttachment()
	{
		GuardedDownloadQueue queue = DownloadQueue::Guard();
		queue->Detach(&m_observer);
	}

private:
	Observer& m_observer;
};

class CompletionRecorder : public Observer
{
public:
	explicit CompletionRecorder(FileInfo* fileInfo) : m_fileInfo(fileInfo) {}

	int CompletedCount() const { return m_completed.load(); }
	bool OutputExistedAtCompletion() const { return m_outputExisted.load(); }
	std::thread::id CompletedThread() const
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		return m_completedThread;
	}

protected:
	void Update(Subject*, void* aspect) override
	{
		const DownloadQueue::Aspect& event = *static_cast<DownloadQueue::Aspect*>(aspect);
		if (event.fileInfo != m_fileInfo)
		{
			return;
		}
		if (event.action == DownloadQueue::eaFileCompleted)
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			m_completedThread = std::this_thread::get_id();
			if (g_Options)
			{
				const char* output = m_fileInfo->GetOutputFilename().c_str();
				m_outputExisted = output && *output && fs::exists(output);
			}
			m_completed.fetch_add(1);
		}
	}

private:
	FileInfo* m_fileInfo;
	mutable std::mutex m_mutex;
	std::thread::id m_completedThread;
	std::atomic<int> m_completed{0};
	std::atomic<bool> m_outputExisted{false};
};

struct CompletionFile
{
	explicit CompletionFile(const fs::path& root, const char* resultName = "result.bin")
	{
		nzbInfo.SetId(1);
		nzbInfo.SetName("test");
		nzbInfo.SetDestDir((root / "dest").string().c_str());
		fileInfo.SetNzbInfo(&nzbInfo);
		fileInfo.SetId(1);
		fileInfo.SetFilename("file.bin");
		fileInfo.SetSize(3);
		fileInfo.SetTotalArticles(1);
		fileInfo.SetRemainingSize(3);
		fileInfo.GetArticles()->push_back(std::make_unique<ArticleInfo>());
		article = fileInfo.GetArticles()->front().get();
		article->SetPartNumber(1);
		article->SetSize(3);
		article->SetSegmentOffset(0);
		article->SetSegmentSize(3);
		article->SetStatus(ArticleInfo::aiRunning);
		resultPath = root / resultName;
		std::ofstream out(resultPath, std::ios::binary);
		out << "abc";
		article->SetResultFilename(resultPath.string().c_str());
	}

	std::shared_ptr<ArticleWriter> MakeWriter(disk::OpenFiles& openFiles)
	{
		auto writer = std::make_shared<ArticleWriter>(openFiles);
		writer->SetFileInfo(&fileInfo);
		writer->SetArticleInfo(article);
		writer->SetTarget(ArticleTargetSnapshot::Take(&fileInfo));
		writer->SetInfoName("test/file.bin [1/1]");
		return writer;
	}

	fs::path OutputPath(const fs::path& root) const { return root / "dest" / "file.bin"; }

	NzbInfo nzbInfo;
	FileInfo fileInfo;
	ArticleInfo* article = nullptr;
	fs::path resultPath;
};

struct CompletionFixture
{
	PumpingSetup setup{"ArticleCache=1\n"};
	async::ExecutorPool control{1};
	async::ExecutorPool networkPool{1};
	network::NetworkComponent network{network::NetworkComponent::Config{.certCheck = false}, networkPool.Next()};
	network::nntp::NntpComponent nntp{
		networkPool, std::make_unique<network::nntp::DialConnectorFactory>(network.GetTlsContexts()), control.At(0),
		HoldingServerConfig(4)};
	async::ExecutorPool diskPool{1};
	disk::DiskComponent diskComponent{diskPool, 1};
	ArticleCache cache{diskComponent.Files()};
	ArticleCacheGuard cacheGuard{cache};
	QueueCoordinator queue{control.At(0), nntp, diskComponent, diskComponent.Files()};
};

enum class FakeWorkerMode
{
	Refuse,
	Run,
	ThrowStd,
	ThrowUnknown,
};

class FakeWorker final : public async::WorkerService
{
public:
	std::atomic<int> calls{0};
	std::atomic<int> runs{0};
	std::atomic<FakeWorkerMode> mode{FakeWorkerMode::Refuse};

	async::Awaitable<bool> Run(std::function<void()> work) override
	{
		++calls;
		const FakeWorkerMode currentMode = mode.load();
		if (currentMode == FakeWorkerMode::ThrowStd)
		{
			throw std::runtime_error("fake worker failure");
		}
		if (currentMode == FakeWorkerMode::ThrowUnknown)
		{
			throw 42;
		}
		if (currentMode == FakeWorkerMode::Run)
		{
			++runs;
			work();
			co_return true;
		}
		co_return false;
	}
};

struct FakeWorkerCompletionFixture
{
	PumpingSetup setup;
	async::ExecutorPool control{1};
	async::ExecutorPool networkPool{1};
	network::NetworkComponent network{network::NetworkComponent::Config{.certCheck = false}, networkPool.Next()};
	network::nntp::NntpComponent nntp{
		networkPool, std::make_unique<network::nntp::DialConnectorFactory>(network.GetTlsContexts()), control.At(0),
		HoldingServerConfig(4)};
	disk::OpenFiles openFiles;
	ArticleCache cache{openFiles};
	ArticleCacheGuard cacheGuard{cache};
	FakeWorker worker;
	QueueCoordinator queue{control.At(0), nntp, worker, openFiles};
};

class ProbeException final : public std::exception
{
public:
	explicit ProbeException(std::function<void()> onWhat) : m_onWhat(std::move(onWhat)) {}
	const char* what() const noexcept override
	{
		if (m_onWhat)
		{
			m_onWhat();
		}
		return "gate probe failure";
	}

private:
	std::function<void()> m_onWhat;
};

// Scripted worker: refusal or exception on the executor, or real work on its own thread, optionally blocked until
// Release(). All counters and synchronization are guarded, so tests never sleep waiting for a worker state.
class ControlledWorker final : public async::WorkerService
{
public:
	enum class Action
	{
		Run,
		Refuse,
		ThrowStd,
		ThrowUnknown,
		ThrowProbe,
		BlockThenRun,
		BlockThenRefuse,
		BlockThenThrowStd,
		BlockThenThrowUnknown,
	};

	void SetActions(std::vector<Action> actions)
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		m_actions = std::move(actions);
		m_nextAction = 0;
	}

	void SetOnWhat(std::function<void()> onWhat)
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		m_onWhat = std::move(onWhat);
	}

	void Release()
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		m_released = true;
		m_cv.notify_all();
	}

	int Calls() const
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		return m_calls;
	}

	int Runs() const
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		return m_runs;
	}

	int Finished() const
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		return m_finished;
	}

	bool WaitForBlocked(int count, std::chrono::milliseconds timeout)
	{
		return WaitFor([&] { return m_blocked >= count; }, timeout);
	}

	bool WaitForFinished(int count, std::chrono::milliseconds timeout)
	{
		return WaitFor([&] { return m_finished >= count; }, timeout);
	}

	std::vector<std::thread::id> RunThreads() const
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		return m_runThreads;
	}

	async::Awaitable<bool> Run(std::function<void()> work) override
	{
		Action action;
		std::function<void()> onWhat;
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			++m_calls;
			action = m_nextAction < m_actions.size() ? m_actions[m_nextAction++] : Action::Run;
			onWhat = m_onWhat;
			m_cv.notify_all();
		}

		switch (action)
		{
		case Action::Refuse:
			co_return false;
		case Action::ThrowStd:
			throw std::runtime_error("fake worker failure");
		case Action::ThrowUnknown:
			throw 42;
		case Action::ThrowProbe:
			throw ProbeException(std::move(onWhat));
		case Action::BlockThenRefuse:
			BlockOnCaller();
			co_return false;
		case Action::BlockThenThrowStd:
			BlockOnCaller();
			throw std::runtime_error("fake worker failure");
		case Action::BlockThenThrowUnknown:
			BlockOnCaller();
			throw 42;
		case Action::Run:
		case Action::BlockThenRun:
			break;
		}

		const bool block = action == Action::BlockThenRun;
		const async::Executor executor = co_await boost::asio::this_coro::executor;
		boost::asio::experimental::concurrent_channel<void(async::ErrorCode, std::exception_ptr)> done(executor, 1);
		std::thread worker(
			[this, block, work = std::move(work), &done]() mutable
			{
				std::exception_ptr failure;
				try
				{
					if (block)
					{
						std::unique_lock<std::mutex> lock(m_mutex);
						++m_blocked;
						m_cv.notify_all();
						m_cv.wait(lock, [this] { return m_released; });
					}
					{
						std::lock_guard<std::mutex> lock(m_mutex);
						++m_runs;
						m_runThreads.push_back(std::this_thread::get_id());
						m_cv.notify_all();
					}
					work();
				}
				catch (...)
				{
					failure = std::current_exception();
				}
				done.try_send(async::ErrorCode{}, std::move(failure));
				{
					std::lock_guard<std::mutex> lock(m_mutex);
					++m_finished;
					m_cv.notify_all();
				}
			});
		const std::exception_ptr failure = co_await done.async_receive(boost::asio::use_awaitable);
		worker.join();
		if (failure)
		{
			std::rethrow_exception(failure);
		}
		co_return true;
	}

private:
	template <typename Pred>
	bool WaitFor(Pred predicate, std::chrono::milliseconds timeout)
	{
		std::unique_lock<std::mutex> lock(m_mutex);
		return m_cv.wait_for(lock, timeout, predicate);
	}

	void BlockOnCaller()
	{
		std::unique_lock<std::mutex> lock(m_mutex);
		++m_blocked;
		m_cv.notify_all();
		m_cv.wait(lock, [this] { return m_released; });
	}

	mutable std::mutex m_mutex;
	std::condition_variable m_cv;
	std::vector<Action> m_actions;
	size_t m_nextAction = 0;
	std::function<void()> m_onWhat;
	int m_calls = 0;
	int m_runs = 0;
	int m_finished = 0;
	int m_blocked = 0;
	bool m_released = false;
	std::vector<std::thread::id> m_runThreads;
};

struct ProgressFixture
{
	explicit ProgressFixture(const char* extraOptions = "") : setup(extraOptions) { g_Options->SetServerMode(true); }

	PumpingSetup setup;
	async::ExecutorPool control{1};
	async::ExecutorPool networkPool{1};
	network::NetworkComponent network{network::NetworkComponent::Config{.certCheck = false}, networkPool.Next()};
	network::nntp::NntpComponent nntp{
		networkPool, std::make_unique<network::nntp::DialConnectorFactory>(network.GetTlsContexts()), control.At(0),
		HoldingServerConfig(4)};
	ControlledWorker worker;
	disk::OpenFiles openFiles;
	QueueCoordinator queue{control.At(0), nntp, worker, openFiles};
};

fs::path QueueDir(PumpingSetup& setup)
{
	return setup.Root() / "queue";
}

void AddChangedProgressNzb(QueueCoordinator& queueCoordinator, int id, const char* name)
{
	GuardedDownloadQueue guard = DownloadQueue::Guard();
	NzbInfo* nzbInfo = AddNzb(*guard, 0);
	nzbInfo->SetId(id);
	nzbInfo->SetName(name);
	nzbInfo->SetDestDir(g_Options->GetDestDir());
	nzbInfo->SetChanged(true);
}

void TriggerSaveChanged(QueueCoordinator& queueCoordinator)
{
	GuardedDownloadQueue guard = DownloadQueue::Guard();
	QueueCoordinatorTest::SaveChanged(queueCoordinator);
}

bool ExecutorResponds(QueueCoordinator& queueCoordinator, std::chrono::milliseconds timeout)
{
	auto done = std::make_shared<std::promise<void>>();
	std::future<void> future = done->get_future();
	QueueCoordinatorTest::Post(queueCoordinator, [done] { done->set_value(); });
	return ReadyWithin(future, timeout);
}

int CountErrorsContaining(std::string_view text)
{
	int count = 0;
	auto messages = g_Log->GuardMessages();
	for (Message& message : *messages)
	{
		if (message.GetKind() == Message::mkError &&
			std::string_view(message.GetText()).find(text) != std::string_view::npos)
		{
			++count;
		}
	}
	return count;
}

} // namespace

// A repair file that was paused after some of its articles were loaded is not needed when the repair is over. What the
// cache and the disk still have of it must go before the folder is moved away: the cache could not write it any more, which
// looked like a full disk and paused all downloads.
BOOST_AUTO_TEST_CASE(DiscardPausedFilesRemovesWhatIsLoadedOfThem)
{
	CompletionFixture fixture;
	NzbInfo nzbInfo;
	const auto addLoaded = [&](const char* name, bool paused)
	{
		FileInfo* fileInfo = AddFile(&nzbInfo, 2);
		fileInfo->SetPaused(paused);
		fileInfo->SetParFile(paused);
		fileInfo->SetSuccessArticles(1);
		fileInfo->SetSuccessSize(100);
		fileInfo->SetCompletedArticles(1);
		fileInfo->SetCachedArticles(1);
		fileInfo->SetRemainingSize(100);
		ArticleInfo* article = fileInfo->GetArticles()->front().get();
		article->SetStatus(ArticleInfo::aiFinished);
		const std::string loaded = (fixture.setup.Root() / name).string();
		std::ofstream(loaded) << "abc";
		article->SetResultFilename(loaded.c_str());
		return fileInfo;
	};
	FileInfo* paused = addLoaded("paused.001", true);
	FileInfo* other = addLoaded("other.001", false);
	FileInfo* untouched = AddFile(&nzbInfo, 2);
	untouched->SetPaused(true);
	untouched->SetRemainingSize(200);
	nzbInfo.SetRemainingSize(400);
	nzbInfo.SetPausedSize(300);

	{
		GuardedDownloadQueue guard = DownloadQueue::Guard();
		fixture.queue.DiscardPausedFiles(&nzbInfo);
	}

	BOOST_CHECK_EQUAL(paused->GetCachedArticles(), 0);
	BOOST_CHECK_EQUAL(paused->GetSuccessArticles(), 0);
	BOOST_CHECK_EQUAL(paused->GetRemainingSize(), 200);
	BOOST_CHECK(paused->GetArticles()->front()->GetStatus() == ArticleInfo::aiUndefined);
	BOOST_CHECK(!fs::exists(fixture.setup.Root() / "paused.001"));

	BOOST_CHECK_EQUAL(other->GetCachedArticles(), 1);
	BOOST_CHECK(fs::exists(fixture.setup.Root() / "other.001"));
	BOOST_CHECK_EQUAL(untouched->GetRemainingSize(), 200);
	BOOST_CHECK_EQUAL(nzbInfo.GetRemainingSize(), 500);
	BOOST_CHECK_EQUAL(nzbInfo.GetPausedSize(), 400);
}

// A completion waits for disk lane capacity asynchronously: the executor keeps running, applies the result only after
// the lane runs the disk work, and does so exactly once on the executor.
BOOST_AUTO_TEST_CASE(CompletionRunsOnWorkerNotExecutorAndWaitsAsynchronouslyWhenLaneFull)
{
	CompletionFixture fixture;
	const std::thread::id executorThread = QueueCoordinatorTest::ExecutorThreadId(fixture.queue);
	BusyDiskLane busy(fixture.diskComponent, 0);
	FillDiskLane(fixture.diskComponent, 0);

	CompletionFile file(fixture.setup.Root());
	CompletionRecorder recorder(&file.fileInfo);
	QueueObserverAttachment attachment(recorder);
	QueueCoordinatorTest::TrackFileCompletion(fixture.queue, 201, &file.fileInfo, file.article,
											  file.MakeWriter(fixture.diskComponent.Files()));
	BOOST_REQUIRE(ReadyWithin(QueueCoordinatorTest::CompleteOnExecutor(
								  fixture.queue, MakeResult(network::nntp::ArticleOutcome::Ok, 201)),
							  std::chrono::seconds(2)));

	std::future<int> pending = QueueCoordinatorTest::PendingCompletionsLater(fixture.queue);
	BOOST_REQUIRE(ReadyWithin(pending, std::chrono::seconds(2)));
	BOOST_CHECK_EQUAL(pending.get(), 1);
	BOOST_CHECK(!fs::exists(file.OutputPath(fixture.setup.Root())));
	BOOST_CHECK_EQUAL(recorder.CompletedCount(), 0);

	QueueCoordinatorTest::Wake(fixture.queue);
	std::promise<void> probe;
	std::future<void> probeDone = probe.get_future();
	QueueCoordinatorTest::Post(fixture.queue, [&probe] { probe.set_value(); });
	BOOST_CHECK(ReadyWithin(probeDone, std::chrono::seconds(2)));

	busy.Release();
	BOOST_REQUIRE(WaitForPendingCompletions(fixture.queue, 0, std::chrono::seconds(5)));
	BOOST_CHECK(fs::exists(file.OutputPath(fixture.setup.Root())));
	BOOST_CHECK_EQUAL(recorder.CompletedCount(), 1);
	BOOST_CHECK(recorder.CompletedThread() == executorThread);
	BOOST_CHECK(recorder.OutputExistedAtCompletion());
	BOOST_CHECK_EQUAL(file.fileInfo.GetSuccessArticles(), 1);
	BOOST_CHECK_EQUAL(file.fileInfo.GetCompletedArticles(), 1);
	BOOST_REQUIRE_EQUAL(file.nzbInfo.GetCompletedFiles()->size(), 1U);
	BOOST_CHECK(file.nzbInfo.GetCompletedFiles()->front().GetStatus() == CompletedFile::cfSuccess);
}

// A worker exception (standard or unknown) follows the same failed-completion path and leaves the executor usable.
BOOST_AUTO_TEST_CASE(CompletionWorkerExceptionFinishesBookkeepingAndWakesPump)
{
	FakeWorkerCompletionFixture fixture;
	fixture.worker.mode = FakeWorkerMode::ThrowStd;

	CompletionFile file(fixture.setup.Root(), "result-std.bin");
	CompletionRecorder recorder(&file.fileInfo);
	QueueObserverAttachment attachment(recorder);
	QueueCoordinatorTest::TrackFileCompletion(fixture.queue, 203, &file.fileInfo, file.article,
											  file.MakeWriter(fixture.openFiles));
	BOOST_REQUIRE(ReadyWithin(QueueCoordinatorTest::CompleteOnExecutor(
								  fixture.queue, MakeResult(network::nntp::ArticleOutcome::Ok, 203)),
							  std::chrono::seconds(2)));
	BOOST_REQUIRE(WaitForPendingCompletions(fixture.queue, 0, std::chrono::seconds(5)));

	BOOST_CHECK_EQUAL(fixture.worker.calls.load(), 1);
	BOOST_CHECK_EQUAL(fixture.worker.runs.load(), 0);
	BOOST_CHECK(!fs::exists(file.OutputPath(fixture.setup.Root())));
	BOOST_CHECK_EQUAL(recorder.CompletedCount(), 1);
	BOOST_CHECK_EQUAL(file.fileInfo.GetSuccessArticles(), 0);
	BOOST_CHECK_EQUAL(file.fileInfo.GetFailedArticles(), 1);
	BOOST_REQUIRE_EQUAL(file.nzbInfo.GetCompletedFiles()->size(), 1U);
	BOOST_CHECK(file.nzbInfo.GetCompletedFiles()->front().GetStatus() == CompletedFile::cfFailure);
	BOOST_CHECK(HasNzbMessage(file.nzbInfo, Message::mkError, "fake worker failure"));

	fixture.worker.mode = FakeWorkerMode::ThrowUnknown;
	CompletionFile unknownFile(fixture.setup.Root(), "result-unknown.bin");
	unknownFile.fileInfo.SetId(2);
	CompletionRecorder unknownRecorder(&unknownFile.fileInfo);
	QueueObserverAttachment unknownAttachment(unknownRecorder);
	QueueCoordinatorTest::TrackFileCompletion(fixture.queue, 204, &unknownFile.fileInfo, unknownFile.article,
											  unknownFile.MakeWriter(fixture.openFiles));
	BOOST_REQUIRE(ReadyWithin(QueueCoordinatorTest::CompleteOnExecutor(
								  fixture.queue, MakeResult(network::nntp::ArticleOutcome::Ok, 204)),
							  std::chrono::seconds(2)));
	BOOST_REQUIRE(WaitForPendingCompletions(fixture.queue, 0, std::chrono::seconds(5)));

	BOOST_CHECK_EQUAL(fixture.worker.calls.load(), 2);
	BOOST_CHECK_EQUAL(fixture.worker.runs.load(), 0);
	BOOST_CHECK_EQUAL(unknownRecorder.CompletedCount(), 1);
	BOOST_CHECK_EQUAL(unknownFile.fileInfo.GetSuccessArticles(), 0);
	BOOST_CHECK_EQUAL(unknownFile.fileInfo.GetFailedArticles(), 1);
	BOOST_REQUIRE_EQUAL(unknownFile.nzbInfo.GetCompletedFiles()->size(), 1U);
	BOOST_CHECK(unknownFile.nzbInfo.GetCompletedFiles()->front().GetStatus() == CompletedFile::cfFailure);
	BOOST_CHECK(HasNzbMessage(unknownFile.nzbInfo, Message::mkError, "unknown"));

	std::promise<void> probe;
	std::future<void> probeDone = probe.get_future();
	QueueCoordinatorTest::Post(fixture.queue, [&probe] { probe.set_value(); });
	BOOST_CHECK(ReadyWithin(probeDone, std::chrono::seconds(2)));
}

// The disk refuses the output of a finished file: the file is not failed, it downloads again after a resume.
BOOST_AUTO_TEST_CASE(CompletionThatCannotWriteRequeuesFileAndPausesDownload)
{
	CompletionFixture fixture;
	CompletionFile file(fixture.setup.Root());
	// A regular file in place of a directory: the destination below it cannot be created.
	std::ofstream(fixture.setup.Root() / "blocker") << "x";
	file.nzbInfo.SetDestDir((fixture.setup.Root() / "blocker" / "dest").string().c_str());
	CompletionRecorder recorder(&file.fileInfo);
	QueueObserverAttachment attachment(recorder);
	QueueCoordinatorTest::TrackFileCompletion(fixture.queue, 210, &file.fileInfo, file.article,
											  file.MakeWriter(fixture.diskComponent.Files()));

	BOOST_REQUIRE(ReadyWithin(QueueCoordinatorTest::CompleteOnExecutor(
								  fixture.queue, MakeResult(network::nntp::ArticleOutcome::Ok, 210)),
							  std::chrono::seconds(2)));
	BOOST_REQUIRE(WaitForPendingCompletions(fixture.queue, 0, std::chrono::seconds(5)));

	BOOST_CHECK(g_WorkState->GetPauseDownload());
	BOOST_CHECK_EQUAL(recorder.CompletedCount(), 0);
	BOOST_CHECK_EQUAL(file.fileInfo.GetFailedArticles(), 0);
	BOOST_CHECK_EQUAL(file.fileInfo.GetSuccessArticles(), 0);
	BOOST_CHECK_EQUAL(file.fileInfo.GetCompletedArticles(), 0);
	BOOST_CHECK(file.nzbInfo.GetCompletedFiles()->empty());
	g_WorkState->SetPauseDownload(false);
}

// A cached article the disk refuses stays in memory, so it is written once there is room again.
BOOST_AUTO_TEST_CASE(FailedCacheFlushKeepsDataAndPausesDownload)
{
	CompletionFixture fixture;
	CompletionFile file(fixture.setup.Root());
	file.article->SetStatus(ArticleInfo::aiFinished);
	file.article->SetResultFilename((fixture.setup.Root() / "missing" / "part.001").string().c_str());
	file.article->AttachSegment(std::make_unique<CachedSegmentData>(fixture.cache.Alloc(3)), 0, 3);
	file.fileInfo.SetCachedArticles(1);

	file.MakeWriter(fixture.diskComponent.Files())->FlushCache();

	BOOST_CHECK(file.article->GetSegmentContent() != nullptr);
	BOOST_CHECK_EQUAL(file.fileInfo.GetCachedArticles(), 1);
	BOOST_CHECK(g_WorkState->GetPauseDownload());
	g_WorkState->SetPauseDownload(false);
	file.article->DiscardSegment();
}

// Stop waits for an accepted completion and its executor continuation: the ticket covers the worker await and the
// bookkeeping, and the result is applied before Stop returns.
BOOST_AUTO_TEST_CASE(CompletionTicketProtectsWorkerAndContinuationUntilStopDrain)
{
	CompletionFixture fixture;
	BusyDiskLane busy(fixture.diskComponent, 0);
	FillDiskLane(fixture.diskComponent, 0);
	CompletionFile file(fixture.setup.Root());
	CompletionRecorder recorder(&file.fileInfo);
	QueueObserverAttachment attachment(recorder);
	QueueCoordinatorTest::TrackFileCompletion(fixture.queue, 205, &file.fileInfo, file.article,
											  file.MakeWriter(fixture.diskComponent.Files()));
	BOOST_REQUIRE(ReadyWithin(QueueCoordinatorTest::CompleteOnExecutor(
								  fixture.queue, MakeResult(network::nntp::ArticleOutcome::Ok, 205)),
							  std::chrono::seconds(2)));
	std::future<int> pending = QueueCoordinatorTest::PendingCompletionsLater(fixture.queue);
	BOOST_REQUIRE(ReadyWithin(pending, std::chrono::seconds(2)));
	BOOST_REQUIRE_EQUAL(pending.get(), 1);

	std::promise<void> stopDone;
	std::future<void> stopFuture = stopDone.get_future();
	std::atomic<bool> completedAtStopReturn{false};
	std::thread stopper(
		[&]
		{
			fixture.queue.Stop();
			completedAtStopReturn.store(recorder.CompletedCount() == 1);
			stopDone.set_value();
		});
	BOOST_CHECK(!ReadyWithin(stopFuture, std::chrono::milliseconds(200)));
	BOOST_CHECK_EQUAL(recorder.CompletedCount(), 0);
	BOOST_CHECK(!fs::exists(file.OutputPath(fixture.setup.Root())));

	busy.Release();
	const bool stopped = ReadyWithin(stopFuture, std::chrono::seconds(5));
	if (!stopped)
	{
		busy.Release();
	}
	stopper.join();
	BOOST_REQUIRE(stopped);
	BOOST_CHECK(completedAtStopReturn.load());
	BOOST_CHECK(fs::exists(file.OutputPath(fixture.setup.Root())));
	BOOST_CHECK_EQUAL(recorder.CompletedCount(), 1);
	BOOST_REQUIRE_EQUAL(file.nzbInfo.GetCompletedFiles()->size(), 1U);
	BOOST_CHECK(file.nzbInfo.GetCompletedFiles()->front().GetStatus() == CompletedFile::cfSuccess);
	std::future<int> finalPending = QueueCoordinatorTest::PendingCompletionsLater(fixture.queue);
	BOOST_REQUIRE(ReadyWithin(finalPending, std::chrono::seconds(2)));
	BOOST_CHECK_EQUAL(finalPending.get(), 0);
}

// The snapshot moves cached segments before the worker await, the queue guard is free while the worker waits, and
// disk completion precedes applying the result on the executor.
BOOST_AUTO_TEST_CASE(CompletionSnapshotAndCacheOrderingPreservedWithoutQueueGuardAcrossAwait)
{
	CompletionFixture fixture;
	const std::thread::id executorThread = QueueCoordinatorTest::ExecutorThreadId(fixture.queue);
	BusyDiskLane busy(fixture.diskComponent, 0);
	FillDiskLane(fixture.diskComponent, 0);
	CompletionFile file(fixture.setup.Root());
	file.article->SetResultFilename("");
	CachedSegmentData segment = fixture.cache.Alloc(3);
	memcpy(segment.GetData(), "abc", 3);
	file.article->AttachSegment(std::make_unique<CachedSegmentData>(std::move(segment)), 0, 3);
	file.fileInfo.SetCachedArticles(1);

	CompletionRecorder recorder(&file.fileInfo);
	QueueObserverAttachment attachment(recorder);
	QueueCoordinatorTest::TrackFileCompletion(fixture.queue, 206, &file.fileInfo, file.article,
											  file.MakeWriter(fixture.diskComponent.Files()));
	BOOST_REQUIRE(ReadyWithin(QueueCoordinatorTest::CompleteOnExecutor(
								  fixture.queue, MakeResult(network::nntp::ArticleOutcome::Ok, 206)),
							  std::chrono::seconds(2)));
	std::future<int> pending = QueueCoordinatorTest::PendingCompletionsLater(fixture.queue);
	BOOST_REQUIRE(ReadyWithin(pending, std::chrono::seconds(2)));
	BOOST_REQUIRE_EQUAL(pending.get(), 1);

	// Snapshot ran before the worker wait: the cached segment left the queue article, the count was cleared so the
	// cache thread cannot select this completing file, and disk work has not run.
	BOOST_CHECK(file.article->GetSegmentContent() == nullptr);
	BOOST_CHECK_EQUAL(file.fileInfo.GetCachedArticles(), 0);
	BOOST_CHECK(!fs::exists(file.OutputPath(fixture.setup.Root())));
	BOOST_CHECK_EQUAL(recorder.CompletedCount(), 0);

	std::promise<void> guardAcquired;
	std::future<void> guardAcquiredFuture = guardAcquired.get_future();
	std::promise<void> releaseGuard;
	std::shared_future<void> releaseGuardFuture = releaseGuard.get_future().share();
	std::thread guardThread(
		[&]
		{
			GuardedDownloadQueue guard = DownloadQueue::Guard();
			guardAcquired.set_value();
			releaseGuardFuture.wait();
		});
	const bool guardFree = ReadyWithin(guardAcquiredFuture, std::chrono::milliseconds(500));
	if (!guardFree)
	{
		busy.Release();
	}
	releaseGuard.set_value();
	guardThread.join();
	BOOST_CHECK(guardFree);
	if (guardFree)
	{
		busy.Release();
	}

	BOOST_REQUIRE(WaitForPendingCompletions(fixture.queue, 0, std::chrono::seconds(5)));
	BOOST_CHECK(fs::exists(file.OutputPath(fixture.setup.Root())));
	const std::string content = [&]
	{
		std::ifstream in(file.OutputPath(fixture.setup.Root()), std::ios::binary);
		return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
	}();
	BOOST_CHECK_EQUAL(content, "abc");
	BOOST_CHECK_EQUAL(recorder.CompletedCount(), 1);
	BOOST_CHECK(recorder.CompletedThread() == executorThread);
	BOOST_CHECK(recorder.OutputExistedAtCompletion());
}

// A closed work gate finishes the completion as failed on the executor with no worker dispatch and no inline disk work.
BOOST_AUTO_TEST_CASE(QueuedCompletionIsNotStartedInlineWhenGateClosed)
{
	FakeWorkerCompletionFixture fixture;
	fixture.worker.mode = FakeWorkerMode::Run;
	CompletionFile file(fixture.setup.Root());
	CompletionRecorder recorder(&file.fileInfo);
	QueueObserverAttachment attachment(recorder);
	QueueCoordinatorTest::TrackFileCompletion(fixture.queue, 207, &file.fileInfo, file.article,
											  file.MakeWriter(fixture.openFiles));
	QueueCoordinatorTest::CloseWorkGate(fixture.queue);
	BOOST_REQUIRE(ReadyWithin(QueueCoordinatorTest::CompleteOnExecutor(
								  fixture.queue, MakeResult(network::nntp::ArticleOutcome::Ok, 207)),
							  std::chrono::seconds(2)));

	BOOST_CHECK_EQUAL(fixture.worker.calls.load(), 0);
	BOOST_CHECK_EQUAL(fixture.worker.runs.load(), 0);
	BOOST_CHECK(!fs::exists(file.OutputPath(fixture.setup.Root())));
	BOOST_CHECK(!fs::exists(file.resultPath));
	BOOST_CHECK_EQUAL(recorder.CompletedCount(), 1);
	BOOST_CHECK_EQUAL(file.fileInfo.GetSuccessArticles(), 0);
	BOOST_CHECK_EQUAL(file.fileInfo.GetFailedArticles(), 1);
	BOOST_REQUIRE_EQUAL(file.nzbInfo.GetCompletedFiles()->size(), 1U);
	BOOST_CHECK(file.nzbInfo.GetCompletedFiles()->front().GetStatus() == CompletedFile::cfFailure);
	BOOST_CHECK(HasNzbMessage(file.nzbInfo, Message::mkError, "work gate"));
	std::future<int> pending = QueueCoordinatorTest::PendingCompletionsLater(fixture.queue);
	BOOST_REQUIRE(ReadyWithin(pending, std::chrono::seconds(2)));
	BOOST_CHECK_EQUAL(pending.get(), 0);

	std::promise<void> probe;
	std::future<void> probeDone = probe.get_future();
	QueueCoordinatorTest::Post(fixture.queue, [&probe] { probe.set_value(); });
	BOOST_CHECK(ReadyWithin(probeDone, std::chrono::seconds(2)));
}

// The progress commit runs on the worker thread, never inline under the caller's guard. Saves requested while it is in
// flight coalesce into one dirty save, which posts one more commit after the gate ends.
BOOST_AUTO_TEST_CASE(ProgressCommitRunsOnWorkerAndCoalescesSaves)
{
	ProgressFixture fixture{"FlushQueue=no\n"};
	const std::thread::id executorThread = QueueCoordinatorTest::ExecutorThreadId(fixture.queue);
	fixture.worker.SetActions({ControlledWorker::Action::BlockThenRun, ControlledWorker::Action::Run});
	AddChangedProgressNzb(fixture.queue, 41, "progress");
	const fs::path queueDir = QueueDir(fixture.setup);

	{
		GuardedDownloadQueue guard = DownloadQueue::Guard();
		QueueCoordinatorTest::SaveChanged(fixture.queue);
		BOOST_CHECK_EQUAL(fixture.worker.Runs(), 0);
	}
	BOOST_REQUIRE(fixture.worker.WaitForBlocked(1, std::chrono::seconds(2)));
	BOOST_CHECK_EQUAL(fixture.worker.Calls(), 1);
	BOOST_CHECK_EQUAL(fixture.worker.Runs(), 0);
	BOOST_CHECK(!fs::exists(queueDir / "progress"));
	BOOST_CHECK(fs::exists(queueDir / "progress.new"));

	// Further saves while the commit is in flight are coalesced by ProgressCommitGate without a second worker call.
	TriggerSaveChanged(fixture.queue);
	TriggerSaveChanged(fixture.queue);
	BOOST_CHECK_EQUAL(fixture.worker.Calls(), 1);

	fixture.worker.Release();
	BOOST_REQUIRE(fixture.worker.WaitForFinished(2, std::chrono::seconds(5)));
	BOOST_REQUIRE(ExecutorResponds(fixture.queue, std::chrono::seconds(2)));
	BOOST_CHECK_EQUAL(fixture.worker.Calls(), 2);
	BOOST_CHECK_EQUAL(fixture.worker.Runs(), 2);
	const std::vector<std::thread::id> runThreads = fixture.worker.RunThreads();
	BOOST_REQUIRE_EQUAL(runThreads.size(), 2U);
	for (std::thread::id thread : runThreads)
	{
		BOOST_CHECK(thread != std::this_thread::get_id());
		BOOST_CHECK(thread != executorThread);
	}
	BOOST_CHECK(fs::exists(queueDir / "progress"));
	BOOST_CHECK(!fs::exists(queueDir / "progress.new"));

	// No dirty flag remained: the executor is idle and no further commit is posted.
	BOOST_REQUIRE(ExecutorResponds(fixture.queue, std::chrono::seconds(2)));
	BOOST_CHECK_EQUAL(fixture.worker.Calls(), 2);
}

// A canceled worker call ends the gate exactly once, logs the failure after ending it, clears the gate for later
// saves, and leaves the executor usable.
BOOST_AUTO_TEST_CASE(ProgressCommitEndsGateOnWorkerRefusalAndException)
{
	// Worker refusal: blocked in flight while saves coalesce, then a refused dispatch logs and posts one dirty save.
	{
		ProgressFixture fixture{"FlushQueue=no\n"};
		fixture.worker.SetActions({ControlledWorker::Action::BlockThenRefuse, ControlledWorker::Action::Run});
		AddChangedProgressNzb(fixture.queue, 51, "refused");
		const fs::path queueDir = QueueDir(fixture.setup);
		const int errorsBefore = CountErrorsContaining("Progress commit refused");

		TriggerSaveChanged(fixture.queue);
		BOOST_REQUIRE(fixture.worker.WaitForBlocked(1, std::chrono::seconds(2)));
		TriggerSaveChanged(fixture.queue);
		BOOST_CHECK_EQUAL(fixture.worker.Calls(), 1);
		fixture.worker.Release();
		BOOST_REQUIRE(fixture.worker.WaitForFinished(1, std::chrono::seconds(5)));
		BOOST_REQUIRE(ExecutorResponds(fixture.queue, std::chrono::seconds(2)));

		BOOST_CHECK_EQUAL(fixture.worker.Calls(), 2);
		BOOST_CHECK_EQUAL(fixture.worker.Runs(), 1);
		BOOST_CHECK_EQUAL(CountErrorsContaining("Progress commit refused") - errorsBefore, 1);
		BOOST_CHECK(fs::exists(queueDir / "progress"));
		BOOST_CHECK(!fs::exists(queueDir / "progress.new"));

		// The gate ended, so a later save starts another commit.
		TriggerSaveChanged(fixture.queue);
		BOOST_REQUIRE(fixture.worker.WaitForFinished(2, std::chrono::seconds(5)));
		BOOST_REQUIRE(ExecutorResponds(fixture.queue, std::chrono::seconds(2)));
		BOOST_CHECK_EQUAL(fixture.worker.Calls(), 3);
		BOOST_CHECK_EQUAL(fixture.worker.Runs(), 2);
		fixture.queue.Stop();
	}

	// Standard worker exception: same coalescing, logging, and gate-clearing behavior.
	{
		ProgressFixture fixture{"FlushQueue=no\n"};
		fixture.worker.SetActions({ControlledWorker::Action::BlockThenThrowStd, ControlledWorker::Action::Run});
		AddChangedProgressNzb(fixture.queue, 52, "throwing");
		const fs::path queueDir = QueueDir(fixture.setup);
		const int errorsBefore = CountErrorsContaining("Progress commit failed: fake worker failure");

		TriggerSaveChanged(fixture.queue);
		BOOST_REQUIRE(fixture.worker.WaitForBlocked(1, std::chrono::seconds(2)));
		TriggerSaveChanged(fixture.queue);
		fixture.worker.Release();
		BOOST_REQUIRE(fixture.worker.WaitForFinished(1, std::chrono::seconds(5)));
		BOOST_REQUIRE(ExecutorResponds(fixture.queue, std::chrono::seconds(2)));

		BOOST_CHECK_EQUAL(fixture.worker.Calls(), 2);
		BOOST_CHECK_EQUAL(fixture.worker.Runs(), 1);
		BOOST_CHECK_EQUAL(CountErrorsContaining("Progress commit failed: fake worker failure") - errorsBefore, 1);
		BOOST_CHECK(fs::exists(queueDir / "progress"));

		TriggerSaveChanged(fixture.queue);
		BOOST_REQUIRE(fixture.worker.WaitForFinished(2, std::chrono::seconds(5)));
		BOOST_REQUIRE(ExecutorResponds(fixture.queue, std::chrono::seconds(2)));
		BOOST_CHECK_EQUAL(fixture.worker.Calls(), 3);
		BOOST_CHECK_EQUAL(fixture.worker.Runs(), 2);
		fixture.queue.Stop();
	}

	// Unknown worker exception follows the same path.
	{
		ProgressFixture fixture{"FlushQueue=no\n"};
		fixture.worker.SetActions({ControlledWorker::Action::BlockThenThrowUnknown, ControlledWorker::Action::Run});
		AddChangedProgressNzb(fixture.queue, 53, "throwing-unknown");
		const int errorsBefore = CountErrorsContaining("Progress commit failed with an unknown exception");

		TriggerSaveChanged(fixture.queue);
		BOOST_REQUIRE(fixture.worker.WaitForBlocked(1, std::chrono::seconds(2)));
		TriggerSaveChanged(fixture.queue);
		fixture.worker.Release();
		BOOST_REQUIRE(fixture.worker.WaitForFinished(1, std::chrono::seconds(5)));
		BOOST_REQUIRE(ExecutorResponds(fixture.queue, std::chrono::seconds(2)));

		BOOST_CHECK_EQUAL(fixture.worker.Calls(), 2);
		BOOST_CHECK_EQUAL(fixture.worker.Runs(), 1);
		BOOST_CHECK_EQUAL(CountErrorsContaining("Progress commit failed with an unknown exception") - errorsBefore, 1);
		fixture.queue.Stop();
	}

	// The exception text is read only after the gate ended: what() probes the gate while the error is formatted.
	{
		ProgressFixture fixture{"FlushQueue=no\n"};
		fixture.worker.SetActions({ControlledWorker::Action::ThrowProbe});
		AddChangedProgressNzb(fixture.queue, 54, "probe");
		std::promise<void> whatDone;
		std::future<void> whatFuture = whatDone.get_future();
		std::atomic<bool> probed{false};
		std::atomic<bool> gateIdleAtWhat{false};
		fixture.worker.SetOnWhat(
			[&]
			{
				if (!probed.exchange(true))
				{
					gateIdleAtWhat.store(QueueCoordinatorTest::TryBeginProgress(fixture.queue));
					whatDone.set_value();
				}
			});
		const int errorsBefore = CountErrorsContaining("gate probe failure");

		TriggerSaveChanged(fixture.queue);
		BOOST_REQUIRE(ReadyWithin(whatFuture, std::chrono::seconds(2)));
		BOOST_REQUIRE(ExecutorResponds(fixture.queue, std::chrono::seconds(2)));
		if (gateIdleAtWhat.load())
		{
			// The probe began a new commit on the idle gate; end it to restore the test fixture.
			QueueCoordinatorTest::EndProgress(fixture.queue);
		}
		BOOST_CHECK(gateIdleAtWhat.load());
		BOOST_CHECK_EQUAL(CountErrorsContaining("gate probe failure") - errorsBefore, 1);
		BOOST_CHECK_EQUAL(fixture.worker.Calls(), 1);
		BOOST_CHECK_EQUAL(fixture.worker.Runs(), 0);
		fixture.queue.Stop();
	}

	// Stop drains an in-flight exception coroutine and closes the executor before the queue is destroyed.
	{
		auto fixture = std::make_unique<ProgressFixture>("FlushQueue=no\n");
		fixture->worker.SetActions({ControlledWorker::Action::BlockThenThrowStd});
		AddChangedProgressNzb(fixture->queue, 55, "stopped-throw");
		const int errorsBefore = CountErrorsContaining("Progress commit failed: fake worker failure");

		TriggerSaveChanged(fixture->queue);
		BOOST_REQUIRE(fixture->worker.WaitForBlocked(1, std::chrono::seconds(2)));
		auto stopDone = std::make_shared<std::promise<void>>();
		std::future<void> stopFuture = stopDone->get_future();
		std::thread stopper(
			[&]
			{
				fixture->queue.Stop();
				stopDone->set_value();
			});
		BOOST_CHECK(!ReadyWithin(stopFuture, std::chrono::milliseconds(200)));
		fixture->worker.Release();
		const bool stopped = ReadyWithin(stopFuture, std::chrono::seconds(5));
		stopper.join();
		BOOST_REQUIRE(stopped);
		BOOST_CHECK_EQUAL(CountErrorsContaining("Progress commit failed: fake worker failure") - errorsBefore, 1);
		BOOST_CHECK_EQUAL(fixture->worker.Calls(), 1);
		BOOST_CHECK_EQUAL(fixture->worker.Runs(), 0);
		fixture.reset();
	}
}

// The queue guard is not held across the worker await: another thread can acquire it while the commit is blocked.
BOOST_AUTO_TEST_CASE(ProgressCommitHoldsNoQueueGuardAcrossAwait)
{
	ProgressFixture fixture{"FlushQueue=no\n"};
	const std::thread::id executorThread = QueueCoordinatorTest::ExecutorThreadId(fixture.queue);
	fixture.worker.SetActions({ControlledWorker::Action::BlockThenRun, ControlledWorker::Action::Run});
	AddChangedProgressNzb(fixture.queue, 61, "guard");
	const fs::path queueDir = QueueDir(fixture.setup);

	TriggerSaveChanged(fixture.queue);
	BOOST_REQUIRE(fixture.worker.WaitForBlocked(1, std::chrono::seconds(2)));
	BOOST_CHECK_EQUAL(fixture.worker.Runs(), 0);

	auto acquired = std::make_shared<std::promise<void>>();
	std::future<void> acquiredFuture = acquired->get_future();
	std::thread guardThread(
		[&]
		{
			GuardedDownloadQueue guard = DownloadQueue::Guard();
			acquired->set_value();
		});
	const bool guardFree = ReadyWithin(acquiredFuture, std::chrono::milliseconds(500));
	if (!guardFree)
	{
		fixture.worker.Release();
	}
	guardThread.join();
	BOOST_REQUIRE(guardFree);

	TriggerSaveChanged(fixture.queue);
	fixture.worker.Release();
	BOOST_REQUIRE(fixture.worker.WaitForFinished(2, std::chrono::seconds(5)));
	BOOST_REQUIRE(ExecutorResponds(fixture.queue, std::chrono::seconds(2)));

	BOOST_CHECK_EQUAL(fixture.worker.Calls(), 2);
	BOOST_CHECK_EQUAL(fixture.worker.Runs(), 2);
	for (std::thread::id thread : fixture.worker.RunThreads())
	{
		BOOST_CHECK(thread != std::this_thread::get_id());
		BOOST_CHECK(thread != executorThread);
	}
	BOOST_CHECK(fs::exists(queueDir / "progress"));
	BOOST_CHECK(!fs::exists(queueDir / "progress.new"));
}

// Stop waits on the commit ticket before closing the executor and running the final synchronous saves.
BOOST_AUTO_TEST_CASE(StopDrainsProgressCommitAndFinalSaves)
{
	ProgressFixture fixture{"FlushQueue=no\nContinuePartial=yes\n"};
	fixture.worker.SetActions({ControlledWorker::Action::BlockThenRun});
	AddChangedProgressNzb(fixture.queue, 77, "final-save");
	const fs::path queueDir = QueueDir(fixture.setup);
	const int closedGateErrorsBefore = CountErrorsContaining("queue work gate is closed");

	TriggerSaveChanged(fixture.queue);
	BOOST_REQUIRE(fixture.worker.WaitForBlocked(1, std::chrono::seconds(2)));
	BOOST_CHECK_EQUAL(fixture.worker.Calls(), 1);
	BOOST_CHECK_EQUAL(fixture.worker.Runs(), 0);
	BOOST_CHECK(!fs::exists(queueDir / "queue"));
	BOOST_CHECK(!fs::exists(queueDir / "progress"));

	auto stopDone = std::make_shared<std::promise<void>>();
	std::future<void> stopFuture = stopDone->get_future();
	std::thread stopper(
		[&]
		{
			fixture.queue.Stop();
			stopDone->set_value();
		});
	BOOST_CHECK(!ReadyWithin(stopFuture, std::chrono::milliseconds(200)));
	BOOST_CHECK_EQUAL(fixture.worker.Runs(), 0);
	BOOST_CHECK(!fs::exists(queueDir / "queue"));

	fixture.worker.Release();
	const bool stopped = ReadyWithin(stopFuture, std::chrono::seconds(5));
	if (!stopped)
	{
		fixture.worker.Release();
	}
	stopper.join();
	BOOST_REQUIRE(stopped);
	BOOST_REQUIRE(fixture.worker.WaitForFinished(1, std::chrono::seconds(2)));
	BOOST_CHECK_EQUAL(fixture.worker.Calls(), 1);
	BOOST_CHECK_EQUAL(fixture.worker.Runs(), 1);
	BOOST_CHECK_EQUAL(fixture.worker.Finished(), 1);

	// The accepted commit finished before the final synchronous save wrote the queue; the progress file is gone.
	BOOST_REQUIRE(fs::exists(queueDir / "queue"));
	BOOST_CHECK(!fs::exists(queueDir / "progress"));
	BOOST_CHECK(!fs::exists(queueDir / "progress.new"));
	const std::string queueData = [&]
	{
		std::ifstream in(queueDir / "queue", std::ios::binary);
		return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
	}();
	BOOST_CHECK(queueData.find("final-save") != std::string::npos);
	// The final partial save is synchronous-only and does not try to enter the closed work gate.
	BOOST_CHECK_EQUAL(CountErrorsContaining("queue work gate is closed") - closedGateErrorsBefore, 0);
}

// A closed work gate fails the progress commit without running it inline; the gate still ends once and is reusable.
// A full save requested while a progress commit is in flight must not wait under the queue guard: the commit's
// continuation resumes on the executor, which may itself be waiting for that guard. The save returns and is finished as
// a full save after the commit ends.
BOOST_AUTO_TEST_CASE(SaveDuringProgressCommitDefersWithoutDeadlock)
{
	ProgressFixture fixture{"FlushQueue=no\n"};
	fixture.worker.SetActions({ControlledWorker::Action::BlockThenRun});
	AddChangedProgressNzb(fixture.queue, 91, "deferred-full-save");
	const fs::path queueDir = QueueDir(fixture.setup);

	TriggerSaveChanged(fixture.queue);
	BOOST_REQUIRE(fixture.worker.WaitForBlocked(1, std::chrono::seconds(2)));
	BOOST_CHECK(fs::exists(queueDir / "progress.new"));
	BOOST_CHECK(!fs::exists(queueDir / "progress"));

	auto saveReturned = std::make_shared<std::promise<void>>();
	std::future<void> saveReturnedFuture = saveReturned->get_future();
	auto releaseGuard = std::make_shared<std::promise<void>>();
	std::shared_future<void> guardReleased = releaseGuard->get_future().share();
	std::thread saver(
		[&]
		{
			GuardedDownloadQueue guard = DownloadQueue::Guard();
			guard->Save();
			saveReturned->set_value();
			guardReleased.wait();
		});
	BOOST_REQUIRE(ReadyWithin(saveReturnedFuture, std::chrono::seconds(2)));

	// A executor handler waits for the queue guard held by the saver, so the commit continuation cannot resume yet.
	auto executorGuard = std::make_shared<std::promise<void>>();
	std::future<void> executorGuardFuture = executorGuard->get_future();
	QueueCoordinatorTest::Post(fixture.queue, [executorGuard]
	{
		GuardedDownloadQueue guard = DownloadQueue::Guard();
		executorGuard->set_value();
	});
	BOOST_CHECK(!ReadyWithin(executorGuardFuture, std::chrono::milliseconds(100)));

	// The worker finishes while the guard is still held: the full save remains deferred and no queue file exists.
	fixture.worker.Release();
	BOOST_REQUIRE(fixture.worker.WaitForFinished(1, std::chrono::seconds(5)));
	BOOST_CHECK(!fs::exists(queueDir / "queue"));

	releaseGuard->set_value();
	saver.join();
	BOOST_REQUIRE(ReadyWithin(executorGuardFuture, std::chrono::seconds(2)));

	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (std::chrono::steady_clock::now() < deadline &&
		   (!fs::exists(queueDir / "queue") || fs::exists(queueDir / "progress")))
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	BOOST_REQUIRE(fs::exists(queueDir / "queue"));
	BOOST_CHECK(!fs::exists(queueDir / "progress"));
	BOOST_CHECK(!fs::exists(queueDir / "progress.new"));
	BOOST_REQUIRE(ExecutorResponds(fixture.queue, std::chrono::seconds(2)));
	BOOST_CHECK_EQUAL(fixture.worker.Calls(), 1);
	BOOST_CHECK_EQUAL(fixture.worker.Runs(), 1);
	const std::string queueData = [&]
	{
		std::ifstream in(queueDir / "queue", std::ios::binary);
		return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
	}();
	BOOST_CHECK(queueData.find("deferred-full-save") != std::string::npos);
}

// A deferred full save supersedes progress commits requested while it is pending; the full save runs once the commit
// ends and leaves the gate reusable.
BOOST_AUTO_TEST_CASE(SaveDuringProgressCommitSupersedesDirtyProgressCommits)
{
	ProgressFixture fixture{"FlushQueue=no\n"};
	fixture.worker.SetActions({ControlledWorker::Action::BlockThenRun, ControlledWorker::Action::Run});
	AddChangedProgressNzb(fixture.queue, 92, "pending-full-save");
	const fs::path queueDir = QueueDir(fixture.setup);

	TriggerSaveChanged(fixture.queue);
	BOOST_REQUIRE(fixture.worker.WaitForBlocked(1, std::chrono::seconds(2)));
	{
		GuardedDownloadQueue guard = DownloadQueue::Guard();
		guard->Save();
		QueueCoordinatorTest::SaveChanged(fixture.queue);
	}
	TriggerSaveChanged(fixture.queue);
	fixture.worker.Release();
	BOOST_REQUIRE(fixture.worker.WaitForFinished(1, std::chrono::seconds(5)));
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (std::chrono::steady_clock::now() < deadline &&
		   (!fs::exists(queueDir / "queue") || fs::exists(queueDir / "progress")))
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	BOOST_REQUIRE(fs::exists(queueDir / "queue"));
	BOOST_CHECK(!fs::exists(queueDir / "progress"));
	BOOST_CHECK(!fs::exists(queueDir / "progress.new"));
	BOOST_REQUIRE(ExecutorResponds(fixture.queue, std::chrono::seconds(2)));
	BOOST_CHECK_EQUAL(fixture.worker.Calls(), 1);
	BOOST_CHECK_EQUAL(fixture.worker.Runs(), 1);

	// The full save cleared the change flags; a new change starts a new progress commit on the idle gate.
	{
		GuardedDownloadQueue guard = DownloadQueue::Guard();
		for (NzbInfo* nzbInfo : guard->GetQueue())
		{
			nzbInfo->SetChanged(true);
		}
		QueueCoordinatorTest::SaveChanged(fixture.queue);
	}
	BOOST_REQUIRE(fixture.worker.WaitForFinished(2, std::chrono::seconds(5)));
	const auto progressDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (std::chrono::steady_clock::now() < progressDeadline && !fs::exists(queueDir / "progress"))
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	BOOST_REQUIRE(ExecutorResponds(fixture.queue, std::chrono::seconds(2)));
	BOOST_CHECK_EQUAL(fixture.worker.Calls(), 2);
	BOOST_CHECK_EQUAL(fixture.worker.Runs(), 2);
	BOOST_CHECK(fs::exists(queueDir / "progress"));
}

BOOST_AUTO_TEST_CASE(ProgressCommitClosedGateEndsGateWithoutInlineCommit)
{
	ProgressFixture fixture{"FlushQueue=no\n"};
	fixture.worker.SetActions({ControlledWorker::Action::Run});
	AddChangedProgressNzb(fixture.queue, 88, "closed-gate");
	const fs::path queueDir = QueueDir(fixture.setup);
	const int errorsBefore = CountErrorsContaining("queue work gate is closed");

	QueueCoordinatorTest::CloseWorkGate(fixture.queue);
	TriggerSaveChanged(fixture.queue);

	BOOST_CHECK_EQUAL(fixture.worker.Calls(), 0);
	BOOST_CHECK_EQUAL(fixture.worker.Runs(), 0);
	BOOST_CHECK(!fs::exists(queueDir / "progress"));
	BOOST_CHECK(fs::exists(queueDir / "progress.new"));
	BOOST_CHECK_EQUAL(CountErrorsContaining("queue work gate is closed") - errorsBefore, 1);
	BOOST_REQUIRE(QueueCoordinatorTest::TryBeginProgress(fixture.queue));
	QueueCoordinatorTest::EndProgress(fixture.queue);
}

BOOST_AUTO_TEST_SUITE_END()
