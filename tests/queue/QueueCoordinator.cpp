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

#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <map>
#include <thread>

#include "tests/network/nntp/ScriptServer.h"
#include "ArticleWriteSink.h"
#include "DiskComponent.h"
#include "DownloadInfo.h"
#include "HistoryCoordinator.h"
#include "NetworkComponent.h"
#include "NntpComponent.h"
#include "Options.h"
#include "PositionalFile.h"
#include "QueueCoordinator.h"
#include "QueueEditor.h"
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
	static void Wake(QueueCoordinator& queueCoordinator) { queueCoordinator.WakeUp(); }

	static void Complete(QueueCoordinator& queueCoordinator, const network::nntp::ArticleResult& result)
	{
		queueCoordinator.OnArticleResult(result);
	}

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

	// Called on the strand, as OnArticleResult calls it: a close that happened inline would run on the strand.
	static void ReleaseOutputFileOnStrand(QueueCoordinator& queueCoordinator, std::shared_ptr<disk::PositionalFile> file)
	{
		boost::asio::post(queueCoordinator.m_strand,
			[&queueCoordinator, file = std::move(file)]() mutable { queueCoordinator.ReleaseOutputFile(std::move(file)); });
	}

	// Runs a handler on the strand and returns the thread that ran it.
	static std::thread::id StrandThreadId(QueueCoordinator& queueCoordinator)
	{
		std::promise<std::thread::id> threadId;
		std::future<std::thread::id> result = threadId.get_future();
		boost::asio::post(queueCoordinator.m_strand, [&threadId] { threadId.set_value(std::this_thread::get_id()); });
		return result.get();
	}
};

BOOST_AUTO_TEST_SUITE(QueueCoordinatorSuite)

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
	QueueCoordinator queue{control.At(0), nntp, diskComponent};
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
	// a WorkState change wakes the queue; closing the strand first keeps that pump from racing the direct scan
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

// An ExtraPriority file of a lower NZB is not held back: the NZB-level rule of the scan decides, as before.
BOOST_AUTO_TEST_CASE(ExtraPriorityFileOfLowerNzbIsNotBlocked)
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

// The pump runs on the strand; reading under the queue guard sees its writes. True when the result was drained.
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

// The output handle of a finished file is closed on a disk lane: its last reference never dies on the queue strand.
BOOST_AUTO_TEST_CASE(ReleasedOutputFileClosesOffStrand)
{
	QueueFixture fixture;
	auto closedOn = std::make_shared<std::promise<std::thread::id>>();
	std::future<std::thread::id> closed = closedOn->get_future();
	auto file = std::shared_ptr<disk::PositionalFile>(new disk::PositionalFile(),
		[closedOn](disk::PositionalFile* handle)
		{
			closedOn->set_value(std::this_thread::get_id());
			delete handle;
		});
	const std::thread::id strandThread = QueueCoordinatorTest::StrandThreadId(fixture.queue);

	QueueCoordinatorTest::ReleaseOutputFileOnStrand(fixture.queue, std::move(file));

	BOOST_REQUIRE(closed.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
	BOOST_CHECK(closed.get() != strandThread);
}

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

// The network queue has room for two articles, so submitted articles stay in it until a result comes back.
struct WithdrawFixture
{
	async::ExecutorPool control{1};
	async::ExecutorPool networkPool{1};
	network::NetworkComponent network{network::NetworkComponent::Config{.certCheck = false}, networkPool.Next()};
	network::nntp::NntpComponent nntp{
		networkPool, std::make_unique<network::nntp::DialConnectorFactory>(network.GetTlsContexts()), control.At(0),
		{.submitCapacity = 2}};
	async::ExecutorPool diskPool{1};
	disk::DiskComponent diskComponent{diskPool, 1};
	QueueCoordinator queue{control.At(0), nntp, diskComponent};
};

// Hands the first two articles of a file to the network queue, which holds them: it has no servers. The caller
// holds the queue lock.
void SubmitTwoArticles(WithdrawFixture& fixture, FileInfo* fileInfo, const uint64_t (&tokens)[2])
{
	for (int i = 0; i < 2; i++)
	{
		ArticleInfo* article = fileInfo->GetArticles()->at(i).get();
		article->SetStatus(ArticleInfo::aiRunning);
		QueueCoordinatorTest::Track(fixture.queue, tokens[i], fileInfo, article, i);

		network::nntp::ArticleJob job;
		job.fileId = fileInfo->GetId();
		job.messageId = "part" + std::to_string(i) + "@test";
		job.token = tokens[i];
		BOOST_REQUIRE(fixture.nntp.Submit(std::move(job)));
	}
	BOOST_REQUIRE_EQUAL(fixture.nntp.Capacity(), 0U);
}

// Puts the first article of a file into the network queue, where it waits for a server. The caller holds the queue lock.
void SubmitFirstArticle(WithdrawFixture& fixture, FileInfo* fileInfo, uint64_t token)
{
	ArticleInfo* article = fileInfo->GetArticles()->front().get();
	article->SetStatus(ArticleInfo::aiRunning);
	fileInfo->SetActiveDownloads(fileInfo->GetActiveDownloads() + 1);
	QueueCoordinatorTest::Track(fixture.queue, token, fileInfo, article);

	network::nntp::ArticleJob job;
	job.fileId = fileInfo->GetId();
	job.messageId = article->GetMessageId();
	job.token = token;
	BOOST_REQUIRE(fixture.nntp.Submit(std::move(job)));
}

// The coordinator registers its own queue as the one the pump reads, so the test edits and fills that queue.
// The caller holds the queue lock.
void EditAsQueueDoes(WithdrawFixture& fixture, DownloadQueue* downloadQueue, int fileId, DownloadQueue::EEditAction action,
	const char* args = nullptr)
{
	QueueEditor editor;
	QueueCoordinator* previous = g_QueueCoordinator;
	g_QueueCoordinator = &fixture.queue;
	editor.EditEntry(downloadQueue, fileId, action, args);
	g_QueueCoordinator = previous;
}

// Pausing a file must take its articles back out of the network queue: they were submitted under the old order
// and would otherwise keep their slots ahead of the file that is first now.
BOOST_AUTO_TEST_CASE(PausedFileArticlesAreWithdrawnFromNetworkQueue)
{
	WithdrawFixture fixture;
	const uint64_t tokens[] = {31, 32};
	FileInfo* fileInfo = nullptr;
	{
		GuardedDownloadQueue guard = DownloadQueue::Guard();
		DownloadQueue* downloadQueue = guard;
		fileInfo = AddFile(AddNzb(*downloadQueue, 0), 2);
		fileInfo->SetActiveDownloads(2);
		SubmitTwoArticles(fixture, fileInfo, tokens);
		EditAsQueueDoes(fixture, downloadQueue, fileInfo->GetId(), DownloadQueue::eaFilePause);
	}

	BOOST_CHECK(WaitForOutstandingEmpty(fixture.queue, std::chrono::seconds(2)));
	GuardedDownloadQueue guard = DownloadQueue::Guard();
	BOOST_CHECK(fileInfo->GetArticles()->at(0)->GetStatus() == ArticleInfo::aiUndefined);
	BOOST_CHECK(fileInfo->GetArticles()->at(1)->GetStatus() == ArticleInfo::aiUndefined);
	BOOST_CHECK_EQUAL(fixture.nntp.Capacity(), 2U);
}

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
			out << "MainDir=" << m_root.string() << "\nDirectWrite=no\nArticleCache=0\nDirectRename=no\nDupeCheck=no\n"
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

	PumpingSetup(const PumpingSetup&) = delete;
	PumpingSetup& operator=(const PumpingSetup&) = delete;

private:
	fs::path m_root;
	std::unique_ptr<Options> m_options;
	Options* m_previousOptions = nullptr;
	bool m_previousTempPause = false;
};

// The pump runs on the strand: the article is read under the queue guard, which sees its writes.
bool WaitForStatus(ArticleInfo* article, ArticleInfo::EStatus status, std::chrono::milliseconds timeout)
{
	const auto deadline = std::chrono::steady_clock::now() + timeout;
	while (std::chrono::steady_clock::now() < deadline)
	{
		{
			GuardedDownloadQueue downloadQueue = DownloadQueue::Guard();
			if (article->GetStatus() == status)
			{
				return true;
			}
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
	return false;
}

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

// An NZB built outside the queue, as the scanner hands it to AddNzbFileToQueue.
std::unique_ptr<NzbInfo> MakeNzb(int priority, const char* name, FileInfo** firstFile)
{
	auto nzbInfo = std::make_unique<NzbInfo>();
	nzbInfo->SetPriority(priority);
	nzbInfo->SetName(name);
	// two articles: together they fill the two slots, so the withdrawn articles of the NZB behind cannot start again
	*firstFile = AddStartableFile(nzbInfo.get(), 2, "file.bin");
	return nzbInfo;
}

} // namespace

// Moving a file to the bottom gives the next article to the file that is first now, not to the withdrawn one.
BOOST_AUTO_TEST_CASE(MovedFileArticlesAreWithdrawnSoFirstFileIsServedNext)
{
	PumpingSetup setup;
	WithdrawFixture fixture;
	const uint64_t tokens[] = {41, 42};
	FileInfo* fileA = nullptr;
	FileInfo* fileB = nullptr;
	{
		GuardedDownloadQueue guard = DownloadQueue::Guard();
		DownloadQueue* downloadQueue = guard;
		NzbInfo* nzbInfo = AddNzb(*downloadQueue, 0);
		nzbInfo->SetName("test");
		fileA = AddStartableFile(nzbInfo, 2, "a.bin");
		fileB = AddStartableFile(nzbInfo, 1, "b.bin");
		fileA->SetActiveDownloads(2);
		SubmitTwoArticles(fixture, fileA, tokens);
		EditAsQueueDoes(fixture, downloadQueue, fileA->GetId(), DownloadQueue::eaFileMoveBottom);
	}

	// B is the first file now: the pump starts its article. Before the withdrawal, A's queued articles held every slot.
	BOOST_CHECK(WaitForStatus(fileB->GetArticles()->front().get(), ArticleInfo::aiRunning, std::chrono::seconds(2)));
}

// The leader is the first file with a waiting article: a file whose articles are all in flight is passed over, and the
// file behind the leader gives its queued article back.
BOOST_AUTO_TEST_CASE(WithdrawalPassesOverFileWithoutWaitingArticle)
{
	PumpingSetup setup;
	WithdrawFixture fixture;
	{
		GuardedDownloadQueue guard = DownloadQueue::Guard();
		DownloadQueue* downloadQueue = guard;
		NzbInfo* nzbInfo = AddNzb(*downloadQueue, 0);
		nzbInfo->SetName("test");
		FileInfo* inFlightFile = AddStartableFile(nzbInfo, 1, "in-flight.bin");
		inFlightFile->GetArticles()->front()->SetStatus(ArticleInfo::aiRunning);
		inFlightFile->SetActiveDownloads(1);
		FileInfo* leaderFile = AddStartableFile(nzbInfo, 2, "leader.bin");
		FileInfo* behindFile = AddStartableFile(nzbInfo, 2, "behind.bin");
		SubmitFirstArticle(fixture, leaderFile, 131);
		SubmitFirstArticle(fixture, behindFile, 132);

		fixture.queue.WithdrawWaitingArticles(downloadQueue);
		// checked under the guard: the pump cannot refill the freed slot before the check
		BOOST_CHECK_EQUAL(fixture.nntp.Capacity(), 1U);
	}
}

// With renames pending, the pump takes the first article of the leader NZB's files before any other article of that NZB.
// Those articles are served next, so they must keep their place in the network queue.
BOOST_AUTO_TEST_CASE(DirectRenamePendingLeaderNzbKeepsFirstArticles)
{
	PumpingSetup setup("DirectRename=yes\n");
	WithdrawFixture fixture;
	{
		GuardedDownloadQueue guard = DownloadQueue::Guard();
		DownloadQueue* downloadQueue = guard;
		NzbInfo* nzbInfo = AddNzb(*downloadQueue, 0);
		nzbInfo->SetName("renamed");
		FileInfo* leaderFile = AddStartableFile(nzbInfo, 2, "leader.bin");
		FileInfo* renameFile = AddStartableFile(nzbInfo, 1, "rename.bin");
		renameFile->SetFilenameConfirmed(false);
		SubmitFirstArticle(fixture, renameFile, 81);

		fixture.queue.WithdrawWaitingArticles(downloadQueue);
		// checked under the guard: the pump cannot start the leader's article before the check
		BOOST_CHECK_EQUAL(fixture.nntp.Capacity(), 1U);
		BOOST_CHECK(leaderFile->GetArticles()->front()->GetStatus() == ArticleInfo::aiUndefined);
	}
}

// A forced file with an article in flight leads, though it has nothing waiting: the normal file's article in flight is
// withdrawn, and the forced article stays in flight.
BOOST_AUTO_TEST_CASE(WithdrawalKeepsForcedBatchAndAbortsNormalBatch)
{
	PumpingSetup setup;
	WithdrawFixture fixture;
	FileInfo* forcedFile = nullptr;
	FileInfo* normalFile = nullptr;
	{
		GuardedDownloadQueue guard = DownloadQueue::Guard();
		DownloadQueue* downloadQueue = guard;
		forcedFile = AddStartableFile(AddNzb(*downloadQueue, NzbInfo::FORCE_PRIORITY), 1, "forced.bin");
		normalFile = AddStartableFile(AddNzb(*downloadQueue, 0), 1, "normal.bin");
		SubmitFirstArticle(fixture, forcedFile, 61);
		SubmitFirstArticle(fixture, normalFile, 62);
		fixture.queue.WithdrawWaitingArticles(downloadQueue);
	}

	BOOST_CHECK(WaitForStatus(normalFile->GetArticles()->front().get(), ArticleInfo::aiUndefined, std::chrono::seconds(2)));
	GuardedDownloadQueue guard = DownloadQueue::Guard();
	BOOST_CHECK(forcedFile->GetArticles()->front()->GetStatus() == ArticleInfo::aiRunning);
}

// Files of one NZB that are all in flight, with nothing waiting, keep their batches: files of the same rank are not
// withdrawn when no file waits.
BOOST_AUTO_TEST_CASE(WithdrawalKeepsInFlightBatchesOfOneNzbWhenNothingWaits)
{
	PumpingSetup setup;
	WithdrawFixture fixture;
	FileInfo* first = nullptr;
	FileInfo* second = nullptr;
	{
		GuardedDownloadQueue guard = DownloadQueue::Guard();
		DownloadQueue* downloadQueue = guard;
		NzbInfo* nzbInfo = AddNzb(*downloadQueue, 0);
		first = AddStartableFile(nzbInfo, 1, "first.bin");
		second = AddStartableFile(nzbInfo, 1, "second.bin");
		SubmitFirstArticle(fixture, first, 81);
		SubmitFirstArticle(fixture, second, 82);

		fixture.queue.WithdrawWaitingArticles(downloadQueue);
		BOOST_CHECK_EQUAL(fixture.nntp.Capacity(), 0U);
	}
	GuardedDownloadQueue guard = DownloadQueue::Guard();
	BOOST_CHECK(first->GetArticles()->front()->GetStatus() == ArticleInfo::aiRunning);
	BOOST_CHECK(second->GetArticles()->front()->GetStatus() == ArticleInfo::aiRunning);
}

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

// An NZB added with a higher priority while the network queue is full takes the slots of the articles behind it.
BOOST_AUTO_TEST_CASE(HigherPriorityNzbAddedWhileQueueFullGetsSlot)
{
	PumpingSetup setup;
	WithdrawFixture fixture;
	const uint64_t tokens[] = {51, 52};
	FileInfo* lowFile = nullptr;
	{
		GuardedDownloadQueue guard = DownloadQueue::Guard();
		DownloadQueue* downloadQueue = guard;
		NzbInfo* lowNzb = AddNzb(*downloadQueue, 0);
		lowNzb->SetName("low");
		lowFile = AddStartableFile(lowNzb, 2, "low.bin");
		lowFile->SetActiveDownloads(2);
		SubmitTwoArticles(fixture, lowFile, tokens);
	}

	FileInfo* highFile = nullptr;
	BOOST_REQUIRE(fixture.queue.AddNzbFileToQueue(MakeNzb(100, "high", &highFile), nullptr, false));

	BOOST_CHECK(WaitForStatus(highFile->GetArticles()->front().get(), ArticleInfo::aiRunning, std::chrono::seconds(2)));
	// the slots are freed at once, the articles go back to undefined when the pump processes their results
	BOOST_CHECK(WaitForStatus(lowFile->GetArticles()->at(0).get(), ArticleInfo::aiUndefined, std::chrono::seconds(2)));
	BOOST_CHECK(WaitForStatus(lowFile->GetArticles()->at(1).get(), ArticleInfo::aiUndefined, std::chrono::seconds(2)));
}

// An NZB added at the end with lower priority changes no order: the articles in the network queue keep their slots.
BOOST_AUTO_TEST_CASE(NzbAddedWithoutOrderChangeWithdrawsNothing)
{
	PumpingSetup setup;
	WithdrawFixture fixture;
	const uint64_t tokens[] = {61, 62};
	{
		GuardedDownloadQueue guard = DownloadQueue::Guard();
		DownloadQueue* downloadQueue = guard;
		NzbInfo* highNzb = AddNzb(*downloadQueue, 100);
		highNzb->SetName("high");
		FileInfo* highFile = AddStartableFile(highNzb, 2, "high.bin");
		highFile->SetActiveDownloads(2);
		SubmitTwoArticles(fixture, highFile, tokens);
	}

	// Added under the guard, as AddNzbFileToQueue does before it calls the same withdrawal.
	GuardedDownloadQueue guard = DownloadQueue::Guard();
	DownloadQueue* downloadQueue = guard;
	FileInfo* lowFile = nullptr;
	downloadQueue->GetQueue()->Add(MakeNzb(0, "low", &lowFile), false);
	fixture.queue.WithdrawWaitingArticles(downloadQueue);
	BOOST_CHECK_EQUAL(fixture.nntp.Capacity(), 0U);
}

// A higher NZB with an article in flight leads, though it has nothing waiting: its queued article is kept, and the queued
// article of the lower NZB is withdrawn.
BOOST_AUTO_TEST_CASE(LeaderKeepsItsQueuedArticles)
{
	PumpingSetup setup;
	WithdrawFixture fixture;
	{
		GuardedDownloadQueue guard = DownloadQueue::Guard();
		DownloadQueue* downloadQueue = guard;
		NzbInfo* topNzb = AddNzb(*downloadQueue, 100);
		topNzb->SetName("top");
		SubmitFirstArticle(fixture, AddStartableFile(topNzb, 1, "top.bin"), 71);

		NzbInfo* leaderNzb = AddNzb(*downloadQueue, 0);
		leaderNzb->SetName("leader");
		SubmitFirstArticle(fixture, AddStartableFile(leaderNzb, 2, "leader.bin"), 72);

		fixture.queue.WithdrawWaitingArticles(downloadQueue);
		// The slots are freed at once; under the guard the pump cannot refill them before the check.
		BOOST_CHECK_EQUAL(fixture.nntp.Capacity(), 1U);
	}
}

// The cursor sits on the first undefined article; a finished article before it is not a waiting one, and the
// file is still the leader that gives the slots back to the file behind it.
BOOST_AUTO_TEST_CASE(LeaderWithFinishedPrefixWithdrawsNextFileArticles)
{
	PumpingSetup setup;
	WithdrawFixture fixture;
	const uint64_t tokens[] = {91, 92};
	{
		GuardedDownloadQueue guard = DownloadQueue::Guard();
		DownloadQueue* downloadQueue = guard;
		NzbInfo* nzbInfo = AddNzb(*downloadQueue, 0);
		nzbInfo->SetName("test");
		FileInfo* leaderFile = AddStartableFile(nzbInfo, 2, "leader.bin");
		leaderFile->GetArticles()->front()->SetStatus(ArticleInfo::aiFinished);
		leaderFile->SetFirstUndefinedArticle(1);
		FileInfo* nextFile = AddStartableFile(nzbInfo, 2, "next.bin");
		nextFile->SetActiveDownloads(2);
		SubmitTwoArticles(fixture, nextFile, tokens);

		fixture.queue.WithdrawWaitingArticles(downloadQueue);
		BOOST_CHECK_EQUAL(fixture.nntp.Capacity(), 2U);
	}
}

// StatMeter notifies WorkState with an unchanged time offset every minute while downloading. Such a notification must not
// withdraw the articles behind the leader: the leader's order did not change. The articles stay in flight; a withdrawn
// one goes back to undefined.
BOOST_AUTO_TEST_CASE(WorkStateNotificationWithoutPauseChangeKeepsQueuedArticles)
{
	PumpingSetup setup;
	WithdrawFixture fixture;
	const uint64_t tokens[] = {93, 94};
	FileInfo* behindFile = nullptr;
	{
		GuardedDownloadQueue guard = DownloadQueue::Guard();
		DownloadQueue* downloadQueue = guard;
		NzbInfo* leaderNzb = AddNzb(*downloadQueue, 100);
		leaderNzb->SetName("leader");
		AddStartableFile(leaderNzb, 2, "leader.bin");

		NzbInfo* nzbInfo = AddNzb(*downloadQueue, 0);
		nzbInfo->SetName("behind");
		behindFile = AddStartableFile(nzbInfo, 2, "behind.bin");
		behindFile->SetActiveDownloads(2);
		SubmitTwoArticles(fixture, behindFile, tokens);
	}

	g_WorkState->SetLocalTimeOffset(g_WorkState->GetLocalTimeOffset());
	std::this_thread::sleep_for(std::chrono::milliseconds(300));

	GuardedDownloadQueue guard = DownloadQueue::Guard();
	BOOST_CHECK(behindFile->GetArticles()->at(0)->GetStatus() == ArticleInfo::aiRunning);
	BOOST_CHECK(behindFile->GetArticles()->at(1)->GetStatus() == ArticleInfo::aiRunning);
}

// A change of the download pause does move the leader: the articles behind it are withdrawn and their slots freed.
BOOST_AUTO_TEST_CASE(WorkStatePauseChangeWithdrawsQueuedArticles)
{
	PumpingSetup setup;
	WithdrawFixture fixture;
	const uint64_t tokens[] = {95, 96};
	FileInfo* behindFile = nullptr;
	{
		GuardedDownloadQueue guard = DownloadQueue::Guard();
		DownloadQueue* downloadQueue = guard;
		NzbInfo* leaderNzb = AddNzb(*downloadQueue, 100);
		leaderNzb->SetName("leader");
		AddStartableFile(leaderNzb, 2, "leader.bin");

		NzbInfo* nzbInfo = AddNzb(*downloadQueue, 0);
		nzbInfo->SetName("behind");
		behindFile = AddStartableFile(nzbInfo, 2, "behind.bin");
		behindFile->SetActiveDownloads(2);
		SubmitTwoArticles(fixture, behindFile, tokens);
	}

	g_WorkState->SetPauseDownload(true);
	std::this_thread::sleep_for(std::chrono::milliseconds(300));
	{
		GuardedDownloadQueue guard = DownloadQueue::Guard();
		BOOST_CHECK(behindFile->GetArticles()->at(0)->GetStatus() == ArticleInfo::aiUndefined);
		BOOST_CHECK(behindFile->GetArticles()->at(1)->GetStatus() == ArticleInfo::aiUndefined);
	}
	g_WorkState->SetPauseDownload(false);
}

namespace
{

struct ServedFixture
{
	ServedFixture() = default;
	explicit ServedFixture(std::vector<std::string> replies) : server(std::move(replies)) {}

	async::ExecutorPool control{1};
	async::ExecutorPool networkPool{1};
	network::NetworkComponent network{network::NetworkComponent::Config{.certCheck = false}, networkPool.Next()};
	async::ExecutorPool diskPool{1};
	disk::DiskComponent diskComponent{diskPool, 1};
	nntptest::ScriptServer server{{"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n"}, true};
	network::nntp::NntpComponent nntp{networkPool,
									  std::make_unique<network::nntp::DialConnectorFactory>(network.GetTlsContexts()),
									  control.At(0), Config()};
	QueueCoordinator queue{control.At(0), nntp, diskComponent};

private:
	network::nntp::NntpComponentConfig Config()
	{
		network::nntp::ServerConfig serverConfig;
		// id 0: the only server slot StatMeter has without a configured ServerPool (see MakeResult)
		serverConfig.view.id = 0;
		serverConfig.view.level = 0;
		serverConfig.connect.host = "127.0.0.1";
		serverConfig.connect.port = server.Port();
		serverConfig.connect.tls = false;
		serverConfig.connect.timeout = std::chrono::seconds(5);
		serverConfig.maxConnections = 1;
		serverConfig.pipelining = network::nntp::PipelineMode::Pipelined;
		network::nntp::NntpComponentConfig config;
		config.submitCapacity = 4;
		config.servers = {serverConfig};
		config.sinkFactory = [this](const network::nntp::ArticleJob& job)
		{ return MakeArticleWriteSink(diskComponent, job); };
		return config;
	}
};

bool WaitForCommands(const nntptest::ScriptServer& server, int count)
{
	for (int i = 0; i < 200 && server.Commands() < count; ++i)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	return server.Commands() >= count;
}

bool WaitForClientClosed(const nntptest::ScriptServer& server, std::chrono::milliseconds timeout)
{
	const auto deadline = std::chrono::steady_clock::now() + timeout;
	while (!server.ClientClosed() && std::chrono::steady_clock::now() < deadline)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	return server.ClientClosed();
}

// Starts a two-article batch of one file on the fixture's connection and waits until it is in flight.
FileInfo* StartBatchOfOldFile(ServedFixture& fixture, int priority = 0, bool extraPriority = false)
{
	const uint64_t tokens[] = {91, 92};
	FileInfo* oldFile = nullptr;
	{
		GuardedDownloadQueue guard = DownloadQueue::Guard();
		DownloadQueue* downloadQueue = guard;
		NzbInfo* oldNzb = AddNzb(*downloadQueue, priority);
		oldNzb->SetName("old");
		oldFile = AddStartableFile(oldNzb, 2, "old.bin");
		oldFile->SetExtraPriority(extraPriority);
		oldFile->GetGroups()->push_back("alt.binaries.test");
		oldFile->SetActiveDownloads(2);
		oldNzb->SetActiveDownloads(2);
		fixture.nntp.SetPaused(true, false);
		for (int i = 0; i < 2; i++)
		{
			ArticleInfo* article = oldFile->GetArticles()->at(i).get();
			article->SetStatus(ArticleInfo::aiRunning);
			QueueCoordinatorTest::Track(fixture.queue, tokens[i], oldFile, article, i);
			network::nntp::ArticleJob job;
			job.fileId = oldFile->GetId();
			job.messageId = article->GetMessageId();
			job.group = "alt.binaries.test";
			job.token = tokens[i];
			BOOST_REQUIRE(fixture.nntp.Submit(std::move(job)));
		}
		fixture.nntp.SetPaused(false, false);
	}
	BOOST_REQUIRE(WaitForCommands(fixture.server, 3)); // GROUP and both BODY commands: the batch is in flight
	return oldFile;
}

} // namespace

// One wakeup is enough to start every waiting article, batch by batch: the batch stops at the network queue's limit, and
// the next run starts the rest as leases take articles off that queue.
BOOST_AUTO_TEST_CASE(QueueCoordinator_WakeupStartsAllWaitingArticles)
{
	PumpingSetup setup;
	ServedFixture fixture;
	{
		GuardedDownloadQueue guard = DownloadQueue::Guard();
		DownloadQueue* downloadQueue = guard;
		NzbInfo* nzbInfo = AddNzb(*downloadQueue, 0);
		FileInfo* fileInfo = AddStartableFile(nzbInfo, 6, "batch.bin");
		fileInfo->GetGroups()->push_back("alt.binaries.test");
	}
	QueueCoordinatorTest::Wake(fixture.queue);
	// 500 ms: well under the one-second tick, which would otherwise rescue a lost wakeup
	for (int i = 0; i < 50 && QueueCoordinatorTest::OutstandingCount(fixture.queue) < 6; ++i)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	BOOST_CHECK_EQUAL(QueueCoordinatorTest::OutstandingCount(fixture.queue), 6U);
}

// The queue can change between two pumps: a pump that finds the download paused starts nothing, and the next pump,
// after the resume, starts the waiting articles. The pump re-reads the queue on every start, so no decision from an
// earlier run is reused.
BOOST_AUTO_TEST_CASE(QueueCoordinator_PausedPumpStartsNothingUntilResume)
{
	PumpingSetup setup;
	ServedFixture fixture;
	{
		GuardedDownloadQueue guard = DownloadQueue::Guard();
		DownloadQueue* downloadQueue = guard;
		NzbInfo* nzbInfo = AddNzb(*downloadQueue, 0);
		FileInfo* fileInfo = AddStartableFile(nzbInfo, 6, "held.bin");
		fileInfo->GetGroups()->push_back("alt.binaries.test");
	}
	g_WorkState->SetPauseDownload(true);
	QueueCoordinatorTest::Wake(fixture.queue);
	std::this_thread::sleep_for(std::chrono::milliseconds(200));
	BOOST_CHECK_EQUAL(QueueCoordinatorTest::OutstandingCount(fixture.queue), 0U);

	g_WorkState->SetPauseDownload(false);
	QueueCoordinatorTest::Wake(fixture.queue);
	for (int i = 0; i < 50 && QueueCoordinatorTest::OutstandingCount(fixture.queue) < 6; ++i)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	BOOST_CHECK_EQUAL(QueueCoordinatorTest::OutstandingCount(fixture.queue), 6U);
}

// A switch to a higher-priority NZB aborts the batch the old file has on its connection; otherwise the batch keeps
// its connection beside the new leader. The server answers GROUP and never answers BODY, so only an abort ends it.
BOOST_AUTO_TEST_CASE(SwitchAbortsBatchOfFileBehindNewLeader)
{
	PumpingSetup setup;
	ServedFixture fixture;
	StartBatchOfOldFile(fixture);

	FileInfo* newFile = nullptr;
	BOOST_REQUIRE(fixture.queue.AddNzbFileToQueue(MakeNzb(100, "high", &newFile), nullptr, false));

	BOOST_CHECK(WaitForClientClosed(fixture.server, std::chrono::seconds(2)));
}

// A forced NZB added behind a batch in flight: the batch is withdrawn, and the pump does not start the older file again
// while the forced NZB has its articles in flight.
BOOST_AUTO_TEST_CASE(ForcedNzbAddedBehindBatchDoesNotRestartOlderFile)
{
	PumpingSetup setup;
	ServedFixture fixture;
	FileInfo* oldFile = StartBatchOfOldFile(fixture);

	FileInfo* forcedFile = nullptr;
	BOOST_REQUIRE(fixture.queue.AddNzbFileToQueue(MakeNzb(NzbInfo::FORCE_PRIORITY, "forced", &forcedFile), nullptr, false));

	// setup check: the forced article is in flight, so the older file can only be restarted by the pump under test
	BOOST_REQUIRE(WaitForStatus(forcedFile->GetArticles()->front().get(), ArticleInfo::aiRunning, std::chrono::seconds(2)));
	BOOST_CHECK(WaitForStatus(oldFile->GetArticles()->at(0).get(), ArticleInfo::aiUndefined, std::chrono::seconds(2)));
	std::this_thread::sleep_for(std::chrono::milliseconds(300));
	GuardedDownloadQueue guard = DownloadQueue::Guard();
	BOOST_CHECK(oldFile->GetArticles()->at(0)->GetStatus() == ArticleInfo::aiUndefined);
	BOOST_CHECK(oldFile->GetArticles()->at(1)->GetStatus() == ArticleInfo::aiUndefined);
}

// A global pause holds the NZBs it does not force, so their batches are aborted as on a switch.
BOOST_AUTO_TEST_CASE(GlobalPauseAbortsBatchOfHeldNzb)
{
	PumpingSetup setup;
	ServedFixture fixture;
	StartBatchOfOldFile(fixture);

	g_WorkState->SetPauseDownload(true);
	const bool closed = WaitForClientClosed(fixture.server, std::chrono::seconds(2));
	g_WorkState->SetPauseDownload(false);
	BOOST_CHECK(closed);
}

// Direct rename probes the first article of a paused par while the data of the group still downloads. The probe must
// reach the server: its answer is what ends the article, and nothing else would end it, since nothing cancels a held
// article here.
BOOST_AUTO_TEST_CASE(PausedParProbeIsServedWhileDataDownloads)
{
	PumpingSetup setup("DirectRename=yes\n");
	ServedFixture fixture({"200 ready\r\n", "211 1 1 1 alt.binaries.test\r\n", "430 no such article\r\n",
						   "430 no such article\r\n"});
	FileInfo* pausedPar = nullptr;
	ArticleInfo* probe = nullptr;
	{
		GuardedDownloadQueue guard = DownloadQueue::Guard();
		DownloadQueue* downloadQueue = guard;
		NzbInfo* nzbInfo = AddNzb(*downloadQueue, 0);
		nzbInfo->SetName("par");
		// two articles: the second one keeps the file in the queue after the probe is answered
		pausedPar = AddStartableFile(nzbInfo, 2, "paused.par2");
		pausedPar->SetFilenameConfirmed(false);
		pausedPar->SetParFile(true);
		pausedPar->SetPaused(true);
		pausedPar->GetGroups()->push_back("alt.binaries.test");
		probe = pausedPar->GetArticles()->front().get();
		// The server answers two BODY commands only. Three articles keep data.bin incomplete: a completed file would
		// reach DeleteFileInfo, which needs the article cache this fixture does not create.
		FileInfo* dataFile = AddStartableFile(nzbInfo, 3, "data.bin");
		dataFile->GetGroups()->push_back("alt.binaries.test");
		// publishes the paused files as held and wakes the pump, as the queue does on an event
		fixture.queue.WithdrawWaitingArticles(downloadQueue);
	}

	BOOST_CHECK(WaitForStatus(probe, ArticleInfo::aiFailed, std::chrono::seconds(2)));
	GuardedDownloadQueue guard = DownloadQueue::Guard();
	BOOST_CHECK_EQUAL(pausedPar->GetActiveDownloads(), 0);
}

// A temporary pause holds an ordinary file, so its batch in flight is aborted.
BOOST_AUTO_TEST_CASE(TemporaryPauseAbortsBatchInFlight)
{
	PumpingSetup setup;
	ServedFixture fixture;
	StartBatchOfOldFile(fixture);

	g_WorkState->SetTempPauseDownload(true);
	const bool closed = WaitForClientClosed(fixture.server, std::chrono::seconds(2));
	g_WorkState->SetTempPauseDownload(false);
	BOOST_CHECK(closed);
}

// Order matrix: each edit that changes who is served next re-applies the order, so the articles the new order no
// longer serves leave the network queue and the new leader's article takes the slot.

// Resuming the first file hands the slot back to it: the next file's submitted articles go back to the queue.
BOOST_AUTO_TEST_CASE(ResumedLeaderWithdrawsNextFileArticles)
{
	PumpingSetup setup;
	WithdrawFixture fixture;
	const uint64_t tokens[] = {51, 52};
	FileInfo* fileA = nullptr;
	FileInfo* fileB = nullptr;
	{
		GuardedDownloadQueue guard = DownloadQueue::Guard();
		DownloadQueue* downloadQueue = guard;
		NzbInfo* nzbInfo = AddNzb(*downloadQueue, 0);
		nzbInfo->SetName("test");
		fileA = AddStartableFile(nzbInfo, 2, "a.bin");
		fileB = AddStartableFile(nzbInfo, 2, "b.bin");
		fileA->SetPaused(true);
		fileB->SetActiveDownloads(2);
		SubmitTwoArticles(fixture, fileB, tokens);
		EditAsQueueDoes(fixture, downloadQueue, fileA->GetId(), DownloadQueue::eaFileResume);
	}

	BOOST_CHECK(WaitForStatus(fileA->GetArticles()->front().get(), ArticleInfo::aiRunning, std::chrono::seconds(2)));
	BOOST_CHECK(WaitForStatus(fileB->GetArticles()->at(0).get(), ArticleInfo::aiUndefined, std::chrono::seconds(2)));
	BOOST_CHECK(WaitForStatus(fileB->GetArticles()->at(1).get(), ArticleInfo::aiUndefined, std::chrono::seconds(2)));
}

// Lowering the priority of the NZB that holds the leader gives the slot to the other NZB at once.
BOOST_AUTO_TEST_CASE(LoweredNzbPriorityWithdrawsItsArticles)
{
	PumpingSetup setup;
	WithdrawFixture fixture;
	const uint64_t tokens[] = {61, 62};
	FileInfo* fileX = nullptr;
	FileInfo* fileY = nullptr;
	{
		GuardedDownloadQueue guard = DownloadQueue::Guard();
		DownloadQueue* downloadQueue = guard;
		NzbInfo* nzbX = AddNzb(*downloadQueue, 0);
		nzbX->SetName("x");
		NzbInfo* nzbY = AddNzb(*downloadQueue, 0);
		nzbY->SetName("y");
		fileX = AddStartableFile(nzbX, 2, "x.bin");
		// Two articles fill the network queue once X is withdrawn; a single one would let X's next article take the free slot.
		fileY = AddStartableFile(nzbY, 2, "y.bin");
		fileX->SetActiveDownloads(2);
		SubmitTwoArticles(fixture, fileX, tokens);
		EditAsQueueDoes(fixture, downloadQueue, nzbX->GetId(), DownloadQueue::eaGroupSetPriority, "-1");
	}

	BOOST_CHECK(WaitForStatus(fileY->GetArticles()->front().get(), ArticleInfo::aiRunning, std::chrono::seconds(2)));
	BOOST_CHECK(WaitForStatus(fileY->GetArticles()->at(1).get(), ArticleInfo::aiRunning, std::chrono::seconds(2)));
	// The withdrawn articles report Canceled to the queue later, so their status is awaited.
	BOOST_CHECK(WaitForStatus(fileX->GetArticles()->at(0).get(), ArticleInfo::aiUndefined, std::chrono::seconds(2)));
	BOOST_CHECK(WaitForStatus(fileX->GetArticles()->at(1).get(), ArticleInfo::aiUndefined, std::chrono::seconds(2)));
}

// A paused file that is moved to the top is still not served, so the articles of the file behind it keep their slots.
BOOST_AUTO_TEST_CASE(PausedFileMovedToTopDoesNotTakeTheSlot)
{
	PumpingSetup setup;
	WithdrawFixture fixture;
	const uint64_t tokens[] = {71, 72};
	FileInfo* fileA = nullptr;
	FileInfo* fileB = nullptr;
	{
		GuardedDownloadQueue guard = DownloadQueue::Guard();
		DownloadQueue* downloadQueue = guard;
		NzbInfo* nzbInfo = AddNzb(*downloadQueue, 0);
		nzbInfo->SetName("test");
		fileA = AddStartableFile(nzbInfo, 2, "a.bin");
		fileB = AddStartableFile(nzbInfo, 2, "b.bin");
		fileA->SetPaused(true);
		fileB->SetActiveDownloads(2);
		SubmitTwoArticles(fixture, fileB, tokens);
		EditAsQueueDoes(fixture, downloadQueue, fileA->GetId(), DownloadQueue::eaFileMoveTop);
	}

	GuardedDownloadQueue guard = DownloadQueue::Guard();
	DownloadQueue* downloadQueue = guard;
	BOOST_CHECK(downloadQueue->GetQueue()->front()->GetFileList()->front().get() == fileA);
	BOOST_CHECK(fileB->GetArticles()->at(0)->GetStatus() == ArticleInfo::aiRunning);
	BOOST_CHECK(fileB->GetArticles()->at(1)->GetStatus() == ArticleInfo::aiRunning);
	BOOST_CHECK(fileA->GetArticles()->at(0)->GetStatus() == ArticleInfo::aiUndefined);
	BOOST_CHECK_EQUAL(fixture.nntp.Capacity(), 0U);
}

// Pause and resume of the leader: its articles leave the network queue on the pause and are submitted again on resume.
BOOST_AUTO_TEST_CASE(PauseThenResumeReturnsLeaderArticlesToTheQueue)
{
	PumpingSetup setup;
	WithdrawFixture fixture;
	const uint64_t tokens[] = {81, 82};
	FileInfo* fileA = nullptr;
	{
		GuardedDownloadQueue guard = DownloadQueue::Guard();
		DownloadQueue* downloadQueue = guard;
		NzbInfo* nzbInfo = AddNzb(*downloadQueue, 0);
		nzbInfo->SetName("test");
		fileA = AddStartableFile(nzbInfo, 2, "a.bin");
		fileA->SetActiveDownloads(2);
		SubmitTwoArticles(fixture, fileA, tokens);
		EditAsQueueDoes(fixture, downloadQueue, fileA->GetId(), DownloadQueue::eaFilePause);
	}
	BOOST_CHECK(WaitForOutstandingEmpty(fixture.queue, std::chrono::seconds(2)));
	{
		GuardedDownloadQueue guard = DownloadQueue::Guard();
		DownloadQueue* downloadQueue = guard;
		EditAsQueueDoes(fixture, downloadQueue, fileA->GetId(), DownloadQueue::eaFileResume);
	}

	BOOST_CHECK(WaitForStatus(fileA->GetArticles()->front().get(), ArticleInfo::aiRunning, std::chrono::seconds(2)));
}

// A temporary pause holds the file the move put behind the new leader: its queued articles are withdrawn at once,
// and the slots stay free until the pause is lifted and the next file is served.
BOOST_AUTO_TEST_CASE(TemporaryPauseWithdrawsHeldFileUntilLifted)
{
	PumpingSetup setup;
	WithdrawFixture fixture;
	const uint64_t tokens[] = {91, 92};
	FileInfo* fileA = nullptr;
	FileInfo* fileB = nullptr;
	{
		GuardedDownloadQueue guard = DownloadQueue::Guard();
		DownloadQueue* downloadQueue = guard;
		NzbInfo* nzbInfo = AddNzb(*downloadQueue, 0);
		nzbInfo->SetName("test");
		fileA = AddStartableFile(nzbInfo, 2, "a.bin");
		fileB = AddStartableFile(nzbInfo, 2, "b.bin");
		fileA->SetActiveDownloads(2);
		SubmitTwoArticles(fixture, fileA, tokens);
	}
	g_WorkState->SetTempPauseDownload(true);
	{
		GuardedDownloadQueue guard = DownloadQueue::Guard();
		DownloadQueue* downloadQueue = guard;
		EditAsQueueDoes(fixture, downloadQueue, fileA->GetId(), DownloadQueue::eaFileMoveBottom);
	}
	// Under the pause A is held, so its queued articles are withdrawn at once and the slots are free for B.
	BOOST_CHECK_EQUAL(fixture.nntp.Capacity(), 2U);

	g_WorkState->SetTempPauseDownload(false);
	BOOST_CHECK(WaitForStatus(fileB->GetArticles()->front().get(), ArticleInfo::aiRunning, std::chrono::seconds(2)));
	BOOST_CHECK(WaitForStatus(fileA->GetArticles()->at(0).get(), ArticleInfo::aiUndefined, std::chrono::seconds(2)));
	BOOST_CHECK(WaitForStatus(fileA->GetArticles()->at(1).get(), ArticleInfo::aiUndefined, std::chrono::seconds(2)));
}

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

// An NZB returned from history goes to the front of the queue, so its articles must take the slots of the queued
// articles of the NZB it passes. ParCheck=force skips the edit that otherwise withdraws them, so only MoveToQueue can.
BOOST_AUTO_TEST_CASE(HistoryReturnWithdrawsArticlesBehindReturnedNzb)
{
	PumpingSetup setup("ParCheck=force\n");
	WithdrawFixture fixture;
	HistoryCoordinator history;
	const uint64_t tokens[] = {111, 112};
	FileInfo* lowFile = nullptr;
	FileInfo* returnedFile = nullptr;
	{
		GuardedDownloadQueue guard = DownloadQueue::Guard();
		DownloadQueue* downloadQueue = guard;
		NzbInfo* lowNzb = AddNzb(*downloadQueue, 0);
		lowNzb->SetName("low");
		lowFile = AddStartableFile(lowNzb, 2, "low.bin");
		lowFile->SetActiveDownloads(2);
		SubmitTwoArticles(fixture, lowFile, tokens);

		auto returnedNzb = std::make_unique<NzbInfo>();
		returnedNzb->SetId(501);
		returnedNzb->SetName("returned");
		returnedNzb->SetPriority(100);
		returnedNzb->SetDestDir(g_Options->GetDestDir());
		fs::create_directories(g_Options->GetDestDir());
		returnedNzb->SetParkedFileCount(1);
		returnedFile = AddStartableFile(returnedNzb.get(), 2, "returned.bin");
		auto historyInfo = std::make_unique<HistoryInfo>(std::move(returnedNzb));
		const int historyId = historyInfo->GetId();
		downloadQueue->GetHistory()->Add(std::move(historyInfo));

		IdList ids{historyId};
		QueueCoordinator* previous = g_QueueCoordinator;
		g_QueueCoordinator = &fixture.queue;
		history.EditList(downloadQueue, &ids, DownloadQueue::eaHistoryReturn, nullptr);
		g_QueueCoordinator = previous;
		// the return happened: a refused return leaves the history item in place and the queue unchanged
		BOOST_REQUIRE(!downloadQueue->GetQueue()->empty());
		BOOST_REQUIRE_EQUAL(std::string(downloadQueue->GetQueue()->front()->GetName()), "returned");
	}

	BOOST_CHECK(WaitForStatus(returnedFile->GetArticles()->front().get(), ArticleInfo::aiRunning, std::chrono::seconds(2)));
	BOOST_CHECK(WaitForStatus(lowFile->GetArticles()->at(0).get(), ArticleInfo::aiUndefined, std::chrono::seconds(2)));
	BOOST_CHECK(WaitForStatus(lowFile->GetArticles()->at(1).get(), ArticleInfo::aiUndefined, std::chrono::seconds(2)));
}

namespace
{

// Two NZBs x and y, each with an extra-priority-capable first file and a plain second file. The expected file is the
// one GetNextArticle serves, derived from develop's scan: an NZB is scanned when it has an extra-priority file, but a
// file takes over only by its own extra flag, then the NZB priority, then queue order.
struct RankingRow
{
	int xPriority;
	bool xExtra;
	bool xExtraPaused;
	int yPriority;
	bool yExtra;
	bool yExtraPaused;
	const char* expected; // x-first, x-second, y-first or y-second
};

} // namespace

// The article the withdrawal keeps queued must be the one GetNextArticle serves. The served file is the leader, and its
// queued articles are never withdrawn, so a withdrawal that picks another leader cancels the served file's article.
BOOST_AUTO_TEST_CASE(RankingTableServesSameFileAsWithdrawalKeeps)
{
	const RankingRow rows[] = {
		{0, false, false, 100, false, false, "y-first"},
		{100, false, false, 100, false, false, "x-first"},
		{0, true, false, 100, false, false, "x-first"},
		{100, false, false, 0, true, false, "y-first"},
		{0, true, false, 100, true, false, "y-first"},
		{100, false, false, 0, true, true, "x-first"},
		{100, true, true, 0, false, false, "x-second"},
		{0, true, true, 100, false, false, "x-second"},
		{100, true, false, 0, true, false, "x-first"},
	};
	PumpingSetup setup;
	for (const RankingRow& row : rows)
	{
		BOOST_TEST_CONTEXT("expected " << row.expected << " for x priority " << row.xPriority << " y priority " << row.yPriority)
		{
			// The queue is declared first: the fixture stops the queue loop before the files it may still read are freed.
			TestDownloadQueue downloadQueue;
			WithdrawFixture fixture;
			NzbInfo* xNzb = AddNzb(downloadQueue, row.xPriority);
			xNzb->SetName("x");
			FileInfo* xFirst = AddStartableFile(xNzb, 2, "x-first.bin");
			FileInfo* xSecond = AddStartableFile(xNzb, 2, "x-second.bin");
			NzbInfo* yNzb = AddNzb(downloadQueue, row.yPriority);
			yNzb->SetName("y");
			FileInfo* yFirst = AddStartableFile(yNzb, 2, "y-first.bin");
			FileInfo* ySecond = AddStartableFile(yNzb, 2, "y-second.bin");
			xFirst->SetExtraPriority(row.xExtra);
			xFirst->SetPaused(row.xExtraPaused);
			yFirst->SetExtraPriority(row.yExtra);
			yFirst->SetPaused(row.yExtraPaused);

			const std::map<std::string_view, FileInfo*> byName = {
				{"x-first", xFirst}, {"x-second", xSecond}, {"y-first", yFirst}, {"y-second", ySecond}};
			FileInfo* expected = byName.at(row.expected);

			FileInfo* fileInfo = nullptr;
			ArticleInfo* articleInfo = nullptr;
			int articleIndex = -1;
			QueueCoordinatorTest::Next(fixture.queue, &downloadQueue, fileInfo, articleInfo, articleIndex);
			BOOST_CHECK(fileInfo == expected);

			// The served file's article must stay queued and the other file's article must be withdrawn, so one slot is free.
			FileInfo* other = expected == xFirst ? yFirst : xFirst;
			SubmitFirstArticle(fixture, expected, 101);
			SubmitFirstArticle(fixture, other, 102);
			fixture.queue.WithdrawWaitingArticles(&downloadQueue);
			BOOST_CHECK_EQUAL(fixture.nntp.Capacity(), 1U);
		}
	}
}

BOOST_AUTO_TEST_SUITE_END()
