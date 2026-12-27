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
#include <memory>
#include <thread>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/use_future.hpp>

#include "ArticleWriteSink.h"
#include "ArticleWriter.h"
#include "FileCompletion.h"
#include "DirectRenamer.h"
#include "DiskComponent.h"
#include "DownloadInfo.h"
#include "OpenFiles.h"
#include "Options.h"
#include "TestSupport.h"

BOOST_AUTO_TEST_SUITE(QueueTest)

namespace
{

struct ArticleCacheGuard
{
	ArticleCache* oldCache = g_ArticleCache;
	~ArticleCacheGuard() { g_ArticleCache = oldCache; }
};

// Attaches a cached article whose bytes exist only in the article cache, not yet on disk.
ArticleInfo* AttachCachedArticle(FileInfo& fileInfo, ArticleCache& cache, int partNumber, int64 offset,
								 const char* data, const fs::path& result)
{
	fileInfo.GetArticles()->push_back(std::make_unique<ArticleInfo>());
	ArticleInfo* article = fileInfo.GetArticles()->back().get();
	article->SetPartNumber(partNumber);
	article->SetSize(3);
	article->SetStatus(ArticleInfo::aiFinished);
	article->SetResultFilename(result.string().c_str());

	CachedSegmentData segment = cache.Alloc(3);
	memcpy(segment.GetData(), data, 3);
	article->AttachSegment(std::make_unique<CachedSegmentData>(std::move(segment)), offset, 3);
	return article;
}

std::string ReadWholeFile(const fs::path& path)
{
	std::ifstream in(path, std::ios::binary);
	return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

} // namespace

// The queue completes a file on the writer of its last article result. When that article failed
// before writing, the writer was never prepared and used to move an empty source path, leaving
// the assembled file under its <id>.out.tmp name.
BOOST_AUTO_TEST_CASE(ArticleWriter_CompletionRecoversOutputNameWithoutPrepare)
{
	const fs::path root = fs::temp_directory_path() / "nzbget-article-writer";
	fs::remove_all(root);
	fs::create_directories(root / "inter");

	const fs::path config = root / "nzbget.conf";
	{
		std::ofstream out(config);
		out << "MainDir=" << root.string() << "\n"
			<< "DirectWrite=yes\n"
			<< "ArticleCache=0\n"
			<< "WriteBuffer=0\n"
			<< "RawArticle=no\n"
			<< "DupeCheck=no\n";
	}

	OptionsGuard optionsGuard;
	Options options("nzbget", config.string().c_str(), true, nullptr, nullptr);
	g_Options = &options;
	TestDownloadQueue queue;

	NzbInfo nzbInfo;
	nzbInfo.SetId(1);
	nzbInfo.SetName("test");
	nzbInfo.SetDestDir((root / "inter").string().c_str());

	FileInfo fileInfo;
	fileInfo.SetNzbInfo(&nzbInfo);
	fileInfo.SetId(1);
	fileInfo.SetFilename("file.bin");
	fileInfo.SetSize(3);
	fileInfo.SetSuccessArticles(1);
	fileInfo.SetOutputInitialized(true);
	fileInfo.GetArticles()->push_back(std::make_unique<ArticleInfo>());
	ArticleInfo* article = fileInfo.GetArticles()->front().get();
	article->SetPartNumber(1);
	article->SetSize(3);
	article->SetStatus(ArticleInfo::aiFailed);

	const fs::path output = root / "inter" / "1.out.tmp";
	{
		std::ofstream out(output);
		out << "abc";
	}
	fileInfo.SetOutputFilename(output.string());

	disk::OpenFiles openFiles;
	ArticleWriter writer(openFiles);
	writer.SetFileInfo(&fileInfo);
	writer.SetArticleInfo(article);
	writer.SetTarget(ArticleTargetSnapshot::Take(&fileInfo));
	writer.SetInfoName("test/file.bin [1/1]");
	// No Prepare(): the failed article never reached the sink.
	FileCompletion(writer).Run();

	const fs::path expected = root / "inter" / "file.bin";
	BOOST_CHECK_EQUAL(fileInfo.GetOutputFilename(), expected.string());
	BOOST_CHECK(fs::exists(expected));
	BOOST_CHECK(!fs::exists(output));
}

// A file removed for health and kept for retry must not lose its cached articles: they reach disk
// so the retry state saved for the file matches the data.
BOOST_AUTO_TEST_CASE(ArticleWriter_DeletedKeptFileFlushesCachedArticlesToDisk)
{
	const fs::path root = fs::temp_directory_path() / "nzbget-article-writer-deleted-kept";
	fs::remove_all(root);
	fs::create_directories(root / "inter");

	const fs::path config = root / "nzbget.conf";
	{
		std::ofstream out(config);
		out << "MainDir=" << root.string() << "\n"
			<< "DirectWrite=no\n"
			<< "ArticleCache=1\n"
			<< "WriteBuffer=0\n"
			<< "RawArticle=no\n"
			<< "DupeCheck=no\n";
	}

	OptionsGuard optionsGuard;
	Options options("nzbget", config.string().c_str(), true, nullptr, nullptr);
	g_Options = &options;
	ArticleCacheGuard cacheGuard;
	disk::OpenFiles openFiles;
	ArticleCache cache(openFiles);
	g_ArticleCache = &cache;

	NzbInfo nzbInfo;
	nzbInfo.SetId(1);
	nzbInfo.SetName("test");
	nzbInfo.SetDestDir((root / "inter").string().c_str());
	nzbInfo.SetDeleteStatus(NzbInfo::dsHealth);

	FileInfo fileInfo;
	fileInfo.SetNzbInfo(&nzbInfo);
	fileInfo.SetId(1);
	fileInfo.SetFilename("file.bin");
	fileInfo.SetSize(6);
	fileInfo.SetOutputInitialized(true);
	fileInfo.SetDeleted(true);
	const fs::path first = root / "inter" / "1.001";
	const fs::path second = root / "inter" / "1.002";
	AttachCachedArticle(fileInfo, cache, 1, 0, "abc", first);
	AttachCachedArticle(fileInfo, cache, 2, 3, "def", second);
	fileInfo.SetCachedArticles(2);

	ArticleWriter writer(openFiles);
	writer.SetFileInfo(&fileInfo);
	writer.SetTarget(ArticleTargetSnapshot::Take(&fileInfo));
	writer.SetInfoName("test/file.bin");
	writer.FlushCache();

	BOOST_CHECK_EQUAL(fileInfo.GetCachedArticles(), 0);
	BOOST_CHECK_EQUAL(cache.GetAllocated(), 0u);
	BOOST_CHECK(!fileInfo.GetArticles()->front()->GetSegmentContent());
	BOOST_CHECK_EQUAL(ReadWholeFile(first), "abc");
	BOOST_CHECK_EQUAL(ReadWholeFile(second), "def");
	BOOST_CHECK(!fs::exists(first.string() + ".tmp"));
	BOOST_CHECK(!fs::exists(second.string() + ".tmp"));
}

// A file removed without retry is discarded from the cache: nothing is written to disk and the memory is released.
BOOST_AUTO_TEST_CASE(ArticleWriter_DeletedFileWithoutRetryDiscardsCachedArticlesWithoutWriting)
{
	const fs::path root = fs::temp_directory_path() / "nzbget-article-writer-deleted-discard";
	fs::remove_all(root);
	fs::create_directories(root / "inter");

	const fs::path config = root / "nzbget.conf";
	{
		std::ofstream out(config);
		out << "MainDir=" << root.string() << "\n"
			<< "DirectWrite=no\n"
			<< "ArticleCache=1\n"
			<< "WriteBuffer=0\n"
			<< "RawArticle=no\n"
			<< "DupeCheck=no\n";
	}

	OptionsGuard optionsGuard;
	Options options("nzbget", config.string().c_str(), true, nullptr, nullptr);
	g_Options = &options;
	ArticleCacheGuard cacheGuard;
	disk::OpenFiles openFiles;
	ArticleCache cache(openFiles);
	g_ArticleCache = &cache;

	NzbInfo nzbInfo;
	nzbInfo.SetId(1);
	nzbInfo.SetName("test");
	nzbInfo.SetDestDir((root / "inter").string().c_str());
	nzbInfo.SetDeleteStatus(NzbInfo::dsManual);

	FileInfo fileInfo;
	fileInfo.SetNzbInfo(&nzbInfo);
	fileInfo.SetId(1);
	fileInfo.SetFilename("file.bin");
	fileInfo.SetSize(6);
	fileInfo.SetOutputInitialized(true);
	fileInfo.SetDeleted(true);
	const fs::path first = root / "inter" / "1.001";
	AttachCachedArticle(fileInfo, cache, 1, 0, "abc", first);
	fileInfo.SetCachedArticles(1);

	ArticleWriter writer(openFiles);
	writer.SetFileInfo(&fileInfo);
	writer.SetTarget(ArticleTargetSnapshot::Take(&fileInfo));
	writer.SetInfoName("test/file.bin");
	writer.FlushCache();

	BOOST_CHECK_EQUAL(fileInfo.GetCachedArticles(), 0);
	BOOST_CHECK(!fileInfo.GetArticles()->front()->GetSegmentContent());
	BOOST_CHECK(fs::is_empty(root / "inter"));
	BOOST_CHECK_EQUAL(cache.GetAllocated(), 0u);
}

// The result name of an article is <temp dir>/<file id>.<three-digit part>; the format is part of the
// on-disk contract between the writer and the completion step.
BOOST_AUTO_TEST_CASE(ArticleWriter_PrepareNamesResultByFileIdAndPadsPartNumber)
{
	const fs::path root = fs::temp_directory_path() / "nzbget-article-writer-name";
	fs::remove_all(root);
	fs::create_directories(root / "inter");

	const fs::path config = root / "nzbget.conf";
	{
		std::ofstream out(config);
		out << "MainDir=" << root.string() << "\n"
			<< "TempDir=" << (root / "inter").string() << "\n"
			<< "DirectWrite=yes\n"
			<< "ArticleCache=0\n"
			<< "WriteBuffer=0\n"
			<< "RawArticle=no\n"
			<< "DupeCheck=no\n";
	}

	OptionsGuard optionsGuard;
	Options options("nzbget", config.string().c_str(), true, nullptr, nullptr);
	g_Options = &options;

	NzbInfo nzbInfo;
	nzbInfo.SetId(1);
	nzbInfo.SetName("test");
	nzbInfo.SetDestDir((root / "inter").string().c_str());

	FileInfo fileInfo;
	fileInfo.SetNzbInfo(&nzbInfo);
	fileInfo.SetId(7);
	fileInfo.SetFilename("file.bin");
	fileInfo.SetSize(3);
	fileInfo.GetArticles()->push_back(std::make_unique<ArticleInfo>());
	ArticleInfo* article = fileInfo.GetArticles()->front().get();
	article->SetPartNumber(5);
	article->SetSize(3);

	disk::OpenFiles openFiles;
	ArticleWriter writer(openFiles);
	writer.SetFileInfo(&fileInfo);
	writer.SetArticleInfo(article);
	writer.SetTarget(ArticleTargetSnapshot::Take(&fileInfo));
	writer.SetInfoName("test/file.bin [5/1]");
	writer.Prepare();

	BOOST_CHECK_EQUAL(article->GetResultFilename(), (root / "inter" / "7.005").string());
}

// A direct rename may give a file a relative name with subdirectories. Completion must create them before moving
// the assembled file there; otherwise the file stays under its <id>.out.tmp name.
BOOST_AUTO_TEST_CASE(ArticleWriter_CompletionCreatesSubdirectoryForRenamedFile)
{
	const fs::path root = fs::temp_directory_path() / "nzbget-article-writer-subdir";
	fs::remove_all(root);
	fs::create_directories(root / "inter");

	const fs::path config = root / "nzbget.conf";
	{
		std::ofstream out(config);
		out << "MainDir=" << root.string() << "\n"
			<< "DirectWrite=yes\n"
			<< "ArticleCache=0\n"
			<< "WriteBuffer=0\n"
			<< "RawArticle=no\n"
			<< "DupeCheck=no\n";
	}

	OptionsGuard optionsGuard;
	Options options("nzbget", config.string().c_str(), true, nullptr, nullptr);
	g_Options = &options;
	TestDownloadQueue queue;

	NzbInfo nzbInfo;
	nzbInfo.SetId(1);
	nzbInfo.SetName("test");
	nzbInfo.SetDestDir((root / "inter").string().c_str());

	FileInfo fileInfo;
	fileInfo.SetNzbInfo(&nzbInfo);
	fileInfo.SetId(1);
	fileInfo.SetFilename("sub/file.bin");
	fileInfo.SetSize(3);
	fileInfo.SetSuccessArticles(1);
	fileInfo.SetOutputInitialized(true);
	fileInfo.GetArticles()->push_back(std::make_unique<ArticleInfo>());
	ArticleInfo* article = fileInfo.GetArticles()->front().get();
	article->SetPartNumber(1);
	article->SetSize(3);
	article->SetStatus(ArticleInfo::aiFailed);

	const fs::path output = root / "inter" / "1.out.tmp";
	{
		std::ofstream out(output);
		out << "abc";
	}
	fileInfo.SetOutputFilename(output.string());

	disk::OpenFiles openFiles;
	ArticleWriter writer(openFiles);
	writer.SetFileInfo(&fileInfo);
	writer.SetArticleInfo(article);
	writer.SetTarget(ArticleTargetSnapshot::Take(&fileInfo));
	writer.SetInfoName("test/sub/file.bin [1/1]");
	FileCompletion(writer).Run();

	const fs::path expected = root / "inter" / "sub" / "file.bin";
	BOOST_CHECK_EQUAL(fileInfo.GetOutputFilename(), expected.string());
	BOOST_CHECK(fs::exists(expected));
	BOOST_CHECK(!fs::exists(output));
}

// Completion closes the registry's open handle on the worker path and forgets it: the rename must not leave the
// registry writing to the old <id>.out.tmp name.
BOOST_AUTO_TEST_CASE(ArticleWriter_CompletionClosesRegisteredOutputHandleOnWorker)
{
	const fs::path root = fs::temp_directory_path() / "nzbget-article-writer-handover";
	fs::remove_all(root);
	fs::create_directories(root / "inter");

	const fs::path config = root / "nzbget.conf";
	{
		std::ofstream out(config);
		out << "MainDir=" << root.string() << "\n"
			<< "DirectWrite=yes\n"
			<< "ArticleCache=0\n"
			<< "WriteBuffer=0\n"
			<< "RawArticle=no\n"
			<< "DupeCheck=no\n";
	}

	OptionsGuard optionsGuard;
	Options options("nzbget", config.string().c_str(), true, nullptr, nullptr);
	g_Options = &options;
	TestDownloadQueue queue;

	NzbInfo nzbInfo;
	nzbInfo.SetId(1);
	nzbInfo.SetName("test");
	nzbInfo.SetDestDir((root / "inter").string().c_str());

	FileInfo fileInfo;
	fileInfo.SetNzbInfo(&nzbInfo);
	fileInfo.SetId(2);
	fileInfo.SetFilename("file.bin");
	fileInfo.SetSize(3);
	fileInfo.SetSuccessArticles(1);
	fileInfo.SetOutputInitialized(true);
	fileInfo.GetArticles()->push_back(std::make_unique<ArticleInfo>());
	ArticleInfo* article = fileInfo.GetArticles()->front().get();
	article->SetPartNumber(1);
	article->SetSize(3);
	article->SetStatus(ArticleInfo::aiFailed);

	const fs::path output = root / "inter" / "2.out.tmp";
	{
		std::ofstream out(output);
		out << "abc";
	}
	fileInfo.SetOutputFilename(output.string());
	disk::OpenFiles openFiles;
	std::string errmsg;
	auto registered = openFiles.Acquire(2, output.string().c_str(), errmsg);
	BOOST_REQUIRE(registered);

	ArticleWriter writer(openFiles);
	writer.SetFileInfo(&fileInfo);
	writer.SetArticleInfo(article);
	writer.SetTarget(ArticleTargetSnapshot::Take(&fileInfo));
	writer.SetInfoName("test/file.bin [1/1]");
	FileCompletion completion(writer);

	std::thread::id workerThread;
	std::promise<void> finished;
	std::future<void> finishedFuture = finished.get_future();
	async::ExecutorPool diskPool{1};
	disk::DiskComponent disk(diskPool, 1);
	BOOST_REQUIRE(disk.TrySend(disk.AssignLane(), [&completion, &workerThread, &finished]
	{
		workerThread = std::this_thread::get_id();
		completion.Run();
		finished.set_value();
	}));

	BOOST_REQUIRE(finishedFuture.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
	BOOST_CHECK(workerThread != std::this_thread::get_id());
	BOOST_CHECK(!registered->IsOpen());
	BOOST_CHECK(openFiles.Release(2) == nullptr);
	BOOST_CHECK(fs::exists(root / "inter" / "file.bin"));
	registered.reset();
}

BOOST_AUTO_TEST_CASE(ArticleWriter_DiskStepsRunOnLaneThread)
{
	const fs::path root = fs::temp_directory_path() / "nzbget-article-writer-lane";
	fs::remove_all(root);
	fs::create_directories(root / "inter");

	const fs::path config = root / "nzbget.conf";
	{
		std::ofstream out(config);
		out << "MainDir=" << root.string() << "\n"
			<< "DirectWrite=yes\n"
			<< "ArticleCache=0\n"
			<< "WriteBuffer=0\n"
			<< "RawArticle=no\n"
			<< "DupeCheck=no\n";
	}

	OptionsGuard optionsGuard;
	Options options("nzbget", config.string().c_str(), true, nullptr, nullptr);
	g_Options = &options;
	TestDownloadQueue queue;

	NzbInfo nzbInfo;
	nzbInfo.SetId(1);
	nzbInfo.SetName("test");
	nzbInfo.SetDestDir((root / "inter").string().c_str());

	FileInfo fileInfo;
	fileInfo.SetNzbInfo(&nzbInfo);
	fileInfo.SetId(2);
	fileInfo.SetFilename("file.bin");
	fileInfo.SetSize(3);
	fileInfo.SetSuccessArticles(1);
	fileInfo.SetOutputInitialized(true);
	fileInfo.GetArticles()->push_back(std::make_unique<ArticleInfo>());
	ArticleInfo* article = fileInfo.GetArticles()->front().get();
	article->SetPartNumber(1);
	article->SetSize(3);
	article->SetStatus(ArticleInfo::aiFailed);

	const fs::path output = root / "inter" / "2.out.tmp";
	{
		std::ofstream out(output);
		out << "abc";
	}
	fileInfo.SetOutputFilename(output.string());
	disk::OpenFiles openFiles;
	std::string errmsg;
	auto registered = openFiles.Acquire(2, output.string().c_str(), errmsg);
	BOOST_REQUIRE(registered);

	ArticleWriter writer(openFiles);
	writer.SetFileInfo(&fileInfo);
	writer.SetArticleInfo(article);
	writer.SetTarget(ArticleTargetSnapshot::Take(&fileInfo));
	writer.SetInfoName("test/file.bin [1/1]");

	// The executor takes the snapshot; the disk steps run on a lane and close the registered handle there.
	FileCompletion completion(writer);
	CompletionJob job = completion.Snapshot();
	std::thread::id workerThread;
	std::promise<void> finished;
	std::future<void> finishedFuture = finished.get_future();
	async::ExecutorPool diskPool{1};
	disk::DiskComponent disk(diskPool, 1);
	BOOST_REQUIRE(disk.TrySend(disk.AssignLane(), [&job, &openFiles, &workerThread, &finished]
	{
		workerThread = std::this_thread::get_id();
		job.RunDisk(openFiles);
		finished.set_value();
	}));

	BOOST_REQUIRE(finishedFuture.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
	BOOST_CHECK(workerThread != std::this_thread::get_id());
	BOOST_CHECK(!registered->IsOpen());
	BOOST_CHECK(openFiles.Release(2) == nullptr);
	BOOST_CHECK(fs::exists(root / "inter" / "file.bin"));
	registered.reset();
}


namespace
{

class CountingAnalyzer final : public ArticleContentAnalyzer
{
public:
	void Reset() override
	{
		++m_resets;
		m_appended = 0;
	}
	void Append(const void*, int len) override { m_appended += len; }
	int m_resets{0};
	int m_appended{0};
};

} // namespace

// A retried article reaches the same output again: each attempt must start the analyzer from empty,
// or bytes of a failed attempt would be counted twice in the file that the next attempt completes.
BOOST_AUTO_TEST_CASE(ArticleWriterOutput_StartResetsAnalyzerForEveryAttempt)
{
	const fs::path root = fs::temp_directory_path() / "nzbget-article-writer-analyzer";
	fs::remove_all(root);
	fs::create_directories(root / "inter");

	const fs::path config = root / "nzbget.conf";
	{
		std::ofstream out(config);
		out << "MainDir=" << root.string() << "\n"
			<< "DirectWrite=yes\n"
			<< "ArticleCache=0\n"
			<< "WriteBuffer=0\n"
			<< "RawArticle=no\n"
			<< "DupeCheck=no\n";
	}

	OptionsGuard optionsGuard;
	Options options("nzbget", config.string().c_str(), true, nullptr, nullptr);
	g_Options = &options;
	TestDownloadQueue queue;

	NzbInfo nzbInfo;
	nzbInfo.SetId(1);
	nzbInfo.SetName("test");
	nzbInfo.SetDestDir((root / "inter").string().c_str());

	FileInfo fileInfo;
	fileInfo.SetNzbInfo(&nzbInfo);
	fileInfo.SetId(1);
	fileInfo.SetFilename("file.bin");
	fileInfo.SetSize(3);
	fileInfo.SetOutputInitialized(true);
	fileInfo.GetArticles()->push_back(std::make_unique<ArticleInfo>());
	ArticleInfo* article = fileInfo.GetArticles()->front().get();
	article->SetPartNumber(1);
	article->SetSize(3);
	const fs::path output = root / "inter" / "1.out.tmp";
	{
		std::ofstream out(output);
		out << "abc";
	}
	fileInfo.SetOutputFilename(output.string());

	disk::OpenFiles openFiles;
	auto writer = std::make_shared<ArticleWriter>(openFiles);
	writer->SetFileInfo(&fileInfo);
	writer->SetArticleInfo(article);
	writer->SetTarget(ArticleTargetSnapshot::Take(&fileInfo));
	writer->SetInfoName("test/file.bin [1/1]");
	auto analyzer = std::make_shared<CountingAnalyzer>();
	ArticleWriterOutput articleOutput(writer, analyzer);

	network::nntp::ArticleMeta meta;
	meta.format = network::nntp::ArticleFormat::Yenc;
	meta.name = "file.bin";
	meta.size = 3;
	meta.fileSize = 3;
	const std::string data = "abc";
	articleOutput.Start(meta, 3);
	articleOutput.Write(std::span<const char>(data));
	articleOutput.Finish(false, 0);

	articleOutput.Start(meta, 3);
	BOOST_CHECK_EQUAL(analyzer->m_resets, 2);
	BOOST_CHECK_EQUAL(analyzer->m_appended, 0);
}

namespace
{

// Helpers for tests that drive a sink against a real writer. Keeps the options and queue alive with the file.
void WriteConfig(const fs::path& config, const fs::path& root, const char* dupeCheck)
{
	std::ofstream out(config);
	out << "MainDir=" << root.string() << "\n"
		<< "DirectWrite=yes\n"
		<< "ArticleCache=0\n"
		<< "WriteBuffer=0\n"
		<< "RawArticle=no\n"
		<< "DupeCheck=" << dupeCheck << "\n";
}

struct PartialDownload
{
	PartialDownload(const fs::path& root, const char* dupeCheck)
	{
		const fs::path config = root / "nzbget.conf";
		WriteConfig(config, root, dupeCheck);
		options = std::make_unique<Options>("nzbget", config.string().c_str(), true, nullptr, nullptr);
		g_Options = options.get();

		nzbInfo = std::make_unique<NzbInfo>();
		nzbInfo->SetId(1);
		nzbInfo->SetName("test");
		nzbInfo->SetDestDir((root / "inter").string().c_str());

		fileInfo = std::make_unique<FileInfo>();
		fileInfo->SetNzbInfo(nzbInfo.get());
		fileInfo->SetId(1);
		fileInfo->SetFilename("file.bin");
		fileInfo->SetSize(300);
		fileInfo->SetOutputInitialized(true);
		fileInfo->GetArticles()->push_back(std::make_unique<ArticleInfo>());
		article = fileInfo->GetArticles()->front().get();
		article->SetPartNumber(1);
		article->SetSize(300);
		const fs::path output = root / "inter" / "1.out.tmp";
		{
			std::ofstream out(output);
			out << "abc";
		}
		fileInfo->SetOutputFilename(output.string());

		writer = std::make_shared<ArticleWriter>(openFiles);
		writer->SetFileInfo(fileInfo.get());
		writer->SetArticleInfo(article);
		writer->SetTarget(ArticleTargetSnapshot::Take(fileInfo.get()));
		writer->SetInfoName("test/file.bin [1/1]");
		target = std::make_shared<ArticleWriterOutput>(writer, nullptr);
	}

	// Declared before options: members are destroyed in reverse, so the guard restores g_Options after Options clears
	// it.
	OptionsGuard optionsGuard;
	std::unique_ptr<Options> options;
	TestDownloadQueue queue;
	std::unique_ptr<NzbInfo> nzbInfo;
	std::unique_ptr<FileInfo> fileInfo;
	ArticleInfo* article{nullptr};
	disk::OpenFiles openFiles;
	std::shared_ptr<ArticleWriter> writer;
	std::shared_ptr<ArticleWriterOutput> target;
};

network::nntp::ArticleMeta YencMeta300()
{
	network::nntp::ArticleMeta meta;
	meta.format = network::nntp::ArticleFormat::Yenc;
	meta.name = "file.bin";
	meta.size = 300;
	meta.fileSize = 300;
	return meta;
}

template <typename Awaitable> auto RunOnContext(boost::asio::io_context& ctx, Awaitable&& awaitable)
{
	ctx.restart();
	auto future = boost::asio::co_spawn(ctx, std::forward<Awaitable>(awaitable), boost::asio::use_future);
	std::thread stopper{[&ctx, &future]
						{
							future.wait();
							ctx.stop();
						}};
	ctx.run();
	stopper.join();
	return future.get();
}

// Returns once every operation queued on the lane before this call has run.
void WaitForLane(async::ExecutorPool& pool, size_t lane)
{
	std::promise<void> done;
	std::future<void> finished = done.get_future();
	boost::asio::post(pool.At(lane), [&done] { done.set_value(); });
	finished.wait();
}

} // namespace

// A temporary file that cannot be renamed onto its result name leaves the article unwritten: Finish reports it.
BOOST_AUTO_TEST_CASE(ArticleWriterOutput_FailedResultRenameIsNotWritten)
{
	const fs::path root = fs::temp_directory_path() / "nzbget-article-writer-rename";
	fs::remove_all(root);
	fs::create_directories(root / "inter");
	fs::create_directories(root / "tmp");
	const fs::path config = root / "nzbget.conf";
	{
		std::ofstream out(config);
		out << "MainDir=" << root.string() << "\n"
			<< "TempDir=" << (root / "tmp").string() << "\n"
			<< "DirectWrite=no\n"
			<< "ArticleCache=0\n"
			<< "WriteBuffer=0\n"
			<< "RawArticle=no\n"
			<< "DupeCheck=no\n";
	}
	OptionsGuard optionsGuard;
	Options options("nzbget", config.string().c_str(), true, nullptr, nullptr);
	g_Options = &options;

	NzbInfo nzbInfo;
	nzbInfo.SetId(1);
	nzbInfo.SetName("test");
	nzbInfo.SetDestDir((root / "inter").string().c_str());

	FileInfo fileInfo;
	fileInfo.SetNzbInfo(&nzbInfo);
	fileInfo.SetId(7);
	fileInfo.SetFilename("file.bin");
	fileInfo.SetSize(3);
	fileInfo.GetArticles()->push_back(std::make_unique<ArticleInfo>());
	ArticleInfo* article = fileInfo.GetArticles()->front().get();
	article->SetPartNumber(1);
	article->SetSize(3);

	// A non-empty directory at the result name makes the rename of the temporary file fail.
	fs::create_directories(root / "tmp" / "7.001");
	std::ofstream(root / "tmp" / "7.001" / "keep") << "x";

	disk::OpenFiles openFiles;
	auto writer = std::make_shared<ArticleWriter>(openFiles);
	writer->SetFileInfo(&fileInfo);
	writer->SetArticleInfo(article);
	writer->SetTarget(ArticleTargetSnapshot::Take(&fileInfo));
	writer->SetInfoName("test/file.bin [1/1]");
	ArticleWriterOutput articleOutput(writer, nullptr);

	const network::nntp::ArticleMeta meta = YencMeta300();
	const std::string data = "abc";
	BOOST_REQUIRE(articleOutput.Start(meta, 3) == network::nntp::StartResult::Started);
	BOOST_REQUIRE(articleOutput.Write(std::span<const char>(data)));
	BOOST_CHECK(!articleOutput.Finish(true, 0));
}

// The owner closes the sink before it deletes the file: Close returns after the lane has finished the output,
// so no lane operation refers to the file afterwards. This is the order the attempt uses.
BOOST_AUTO_TEST_CASE(ArticleWriter_ClosedSinkLeavesNoLaneOperationOnFile)
{
	const fs::path root = fs::temp_directory_path() / "nzbget-article-writer-closed";
	fs::remove_all(root);
	fs::create_directories(root / "inter");
	PartialDownload download(root, "no");

	boost::asio::io_context ctx;
	async::ExecutorPool pool(1);
	disk::DiskComponent disk(pool, 4);
	auto sink = std::make_unique<ArticleWriteSink>(disk, download.target);
	const std::string data(100, 'x');
	const auto begun = RunOnContext(ctx,
									[](network::nntp::ArticleSink& sink, network::nntp::ArticleMeta meta,
									   std::string data) -> network::Awaitable<network::Result<void>>
									{
										if (auto r = co_await sink.Begin(meta, 0); r.has_error()) co_return r.error();
										co_return co_await sink.Write(std::span<const char>(data));
									}(*sink, YencMeta300(), data));
	BOOST_REQUIRE(!begun.has_error());

	RunOnContext(ctx,
				 [](network::nntp::ArticleSink& sink) -> network::Awaitable<network::Result<void>>
				 {
					 co_await sink.Close(false);
					 co_return network::Result<void>{};
				 }(*sink));
	sink.reset();
	download.fileInfo.reset(); // the owner deletes the file once the result is in
	disk.Stop();
}

// The writer decides duplicates from the snapshot taken when the article job was created: a duplicate-mode change
// after that must not change an attempt that already started.
BOOST_AUTO_TEST_CASE(ArticleWriter_StartUsesDupeModeFromSnapshot)
{
	const fs::path root = fs::temp_directory_path() / "nzbget-article-writer-snapshot";
	fs::remove_all(root);
	fs::create_directories(root / "inter");
	PartialDownload download(root, "yes");
	download.fileInfo->SetOutputInitialized(false);
	{
		std::ofstream existing(root / "inter" / "file.bin");
		existing << "old";
	}

	download.nzbInfo->SetDupeMode(dmForce);
	const auto started = download.target->Start(YencMeta300(), 300);
	BOOST_CHECK(started == network::nntp::StartResult::Duplicate);
}

// G3: the path a sink takes when it is dropped open without Close: the file is deleted before the lane runs the
// Finish(false) queued by the destructor. The writer reads only its snapshot there, so it never touches the deleted
// FileInfo.
BOOST_AUTO_TEST_CASE(ArticleWriter_DroppedSinkDoesNotReadDeletedFile)
{
	const fs::path root = fs::temp_directory_path() / "nzbget-article-writer-dropped";
	fs::remove_all(root);
	fs::create_directories(root / "inter");
	PartialDownload download(root, "no");

	boost::asio::io_context ctx;
	async::ExecutorPool pool(1);
	disk::DiskComponent disk(pool, 4);
	auto sink = std::make_unique<ArticleWriteSink>(disk, download.target);
	const std::string data(100, 'x');
	const auto begun = RunOnContext(ctx,
									[](network::nntp::ArticleSink& sink, network::nntp::ArticleMeta meta,
									   std::string data) -> network::Awaitable<network::Result<void>>
									{
										if (auto r = co_await sink.Begin(meta, 0); r.has_error()) co_return r.error();
										co_return co_await sink.Write(std::span<const char>(data));
									}(*sink, YencMeta300(), data));
	BOOST_REQUIRE(!begun.has_error());

	// Park lane 1: the Finish(false) that the sink's destructor queues waits behind this.
	std::promise<void> release;
	std::future<void> released = release.get_future();
	boost::asio::post(pool.At(1), [&released] { released.wait(); });
	sink.reset();
	download.fileInfo.reset();
	release.set_value();
	WaitForLane(pool, 1);
	disk.Stop();
}

// G1: the owner changes the queue's duplicate mode while the lane runs an attempt. The lane reads only the
// snapshot taken before the post, so the attempt starts as if the mode never changed. debug-tsan reports a race
// if the lane reads queue fields again.
BOOST_AUTO_TEST_CASE(ArticleWriter_LaneReadsQueueFieldsWithoutSharedAccess)
{
	const fs::path root = fs::temp_directory_path() / "nzbget-article-writer-race";
	fs::remove_all(root);
	fs::create_directories(root / "inter");
	PartialDownload download(root, "yes");

	// Declared before the pool: the pool joins its lane threads first, so the lane never outlives the promise.
	std::promise<network::nntp::StartResult> started;
	std::future<network::nntp::StartResult> startedFuture = started.get_future();
	async::ExecutorPool pool(1);
	// The lane reads DupeMode in Start; the owner writes it right after the post, with no wait for the lane.
	auto meta = YencMeta300();
	boost::asio::post(pool.At(1),
					  [target = download.target, meta, &started] { started.set_value(target->Start(meta, 300)); });
	download.nzbInfo->SetDupeMode(dmForce);
	BOOST_CHECK(startedFuture.get() == network::nntp::StartResult::Started);
}

namespace
{

void WriteRenameConfig(const fs::path& config, const fs::path& root, bool directWrite)
{
	std::ofstream out(config);
	out << "MainDir=" << root.string() << "\n"
		<< "DirectWrite=" << (directWrite ? "yes" : "no") << "\n"
		<< "ArticleCache=1\n"
		<< "WriteBuffer=0\n"
		<< "RawArticle=no\n"
		<< "DupeCheck=no\n";
}

int CountFilesNamed(const fs::path& root, const std::string& name)
{
	int count = 0;
	for (const auto& entry : fs::recursive_directory_iterator(root))
	{
		if (entry.is_regular_file() && entry.path().filename() == name)
		{
			count++;
		}
	}
	return count;
}

// What stands in the way of the file in its new destination.
enum class Obstacle { None, OccupiedTarget, BlockedDestination };

// Completes file.bin, assembled in old/, after its NZB moved to new/. With renameDuringCompletion the move happens
// after the completion took its destination snapshot: the rename runs between the disk phase and post-processing.
// forced: the file was loaded from the saved state and is written in place, as with DirectWrite.
void CompleteFileAfterRename(const fs::path& root, bool directWrite, bool cached, bool renameDuringCompletion,
							 Obstacle obstacle = Obstacle::None, bool forced = false)
{
	BOOST_TEST_CONTEXT("DirectWrite=" << directWrite << " ArticleCache=" << cached << " forced=" << forced
						<< " renameDuringCompletion=" << renameDuringCompletion << " obstacle=" << static_cast<int>(obstacle));

	fs::remove_all(root);
	const fs::path oldDir = root / "old";
	const fs::path newDir = root / "new";
	fs::create_directories(oldDir);

	const fs::path config = root / "nzbget.conf";
	WriteRenameConfig(config, root, directWrite);

	OptionsGuard optionsGuard;
	Options options("nzbget", config.string().c_str(), true, nullptr, nullptr);
	g_Options = &options;
	ArticleCacheGuard cacheGuard;
	disk::OpenFiles openFiles;
	ArticleCache cache(openFiles);
	g_ArticleCache = &cache;
	TestDownloadQueue queue;

	NzbInfo nzbInfo;
	nzbInfo.SetId(1);
	nzbInfo.SetName("test");
	nzbInfo.SetDestDir(oldDir.string().c_str());

	FileInfo fileInfo;
	fileInfo.SetNzbInfo(&nzbInfo);
	fileInfo.SetId(1);
	fileInfo.SetFilename("file.bin");
	fileInfo.SetSize(3);
	fileInfo.SetSuccessArticles(1);
	fileInfo.SetOutputInitialized(true);

	// In-place writing keeps the assembled data in the output file; the cache holds it until completion.
	const bool inPlace = directWrite || forced;
	const fs::path output = forced ? oldDir / "file.bin" : oldDir / "1.out.tmp";
	const fs::path result = oldDir / "1.001";
	if (cached)
	{
		AttachCachedArticle(fileInfo, cache, 1, 0, "abc", result);
		fileInfo.SetCachedArticles(1);
	}
	else
	{
		fileInfo.GetArticles()->push_back(std::make_unique<ArticleInfo>());
		ArticleInfo* article = fileInfo.GetArticles()->back().get();
		article->SetPartNumber(1);
		article->SetSize(3);
		article->SetStatus(ArticleInfo::aiFinished);
		article->SetResultFilename(result.string().c_str());
		if (!inPlace)
		{
			std::ofstream(result) << "abc";
		}
	}
	if (inPlace)
	{
		std::ofstream(output) << (cached ? "" : "abc");
		fileInfo.SetOutputFilename(output.string());
	}
	fileInfo.SetForceDirectWrite(forced);

	ArticleWriter writer(openFiles);
	writer.SetFileInfo(&fileInfo);
	writer.SetTarget(ArticleTargetSnapshot::Take(&fileInfo));
	writer.SetInfoName("test/file.bin");

	if (obstacle == Obstacle::OccupiedTarget)
	{
		fs::create_directories(newDir);
		std::ofstream(newDir / "file.bin") << "zzz";
	}
	else if (obstacle == Obstacle::BlockedDestination)
	{
		std::ofstream(newDir) << "not a directory";
	}

	if (!renameDuringCompletion)
	{
		nzbInfo.SetDestDir(newDir.string().c_str());
	}
	FileCompletion completion(writer);
	CompletionJob job = completion.Snapshot();
	CompletionResult completionResult = job.RunDisk(openFiles);
	if (renameDuringCompletion)
	{
		nzbInfo.SetDestDir(newDir.string().c_str());
	}
	completion.ApplyResult(completionResult);

	if (obstacle == Obstacle::BlockedDestination)
	{
		BOOST_CHECK_EQUAL(fileInfo.GetOutputFilename(), (oldDir / "file.bin").string());
		BOOST_CHECK_EQUAL(ReadWholeFile(oldDir / "file.bin"), "abc");
		BOOST_CHECK(forced || !fs::exists(output));
		BOOST_CHECK_EQUAL(CountFilesNamed(root, "file.bin"), 1);
		return;
	}
	if (obstacle == Obstacle::OccupiedTarget)
	{
		BOOST_CHECK_EQUAL(ReadWholeFile(newDir / "file.bin"), "zzz");
		BOOST_CHECK_EQUAL(fs::path(fileInfo.GetOutputFilename()).parent_path().string(), newDir.string());
		BOOST_CHECK_EQUAL(ReadWholeFile(fileInfo.GetOutputFilename()), "abc");
		BOOST_CHECK(!fs::exists(oldDir / "file.bin"));
		BOOST_CHECK(!fs::exists(output));
		return;
	}

	BOOST_CHECK_EQUAL(fileInfo.GetOutputFilename(), (newDir / "file.bin").string());
	BOOST_CHECK_EQUAL(ReadWholeFile(newDir / "file.bin"), "abc");
	BOOST_CHECK(!fs::exists(oldDir / "file.bin"));
	BOOST_CHECK(!fs::exists(output));
	BOOST_CHECK_EQUAL(CountFilesNamed(root, "file.bin"), 1);
}

} // namespace

// The NZB's destination can change while its files are assembled. Whatever the write mode and cache state, the
// file must end in the destination that is current at completion: one copy, no stale output name.
BOOST_AUTO_TEST_CASE(ArticleWriter_CompletionFollowsNzbRenameInEveryWriteMode)
{
	const fs::path root = fs::temp_directory_path() / "nzbget-article-writer-rename-matrix";
	for (bool directWrite : {false, true})
	{
		for (bool cached : {false, true})
		{
			for (bool forced : {false, true})
			{
				for (bool renameDuringCompletion : {false, true})
				{
					CompleteFileAfterRename(root, directWrite, cached, renameDuringCompletion, Obstacle::None, forced);
				}
			}
		}
	}
	fs::remove_all(root);
}

// Control: a completed file whose recorded name already carries its subdirectory follows the NZB. The name written
// at completion is covered by CompletedFileNameIsRelativeToDestDirTest.
BOOST_AUTO_TEST_CASE(ArticleWriter_MoveCompletedFilesMovesRelativeNameControl)
{
	const fs::path root = fs::temp_directory_path() / "nzbget-article-writer-move-subdir";
	fs::remove_all(root);
	const fs::path oldDir = root / "old";
	const fs::path newDir = root / "new";
	fs::create_directories(oldDir / "sub");
	const fs::path config = root / "nzbget.conf";
	WriteRenameConfig(config, root, false);
	OptionsGuard optionsGuard;
	Options options("nzbget", config.string().c_str(), true, nullptr, nullptr);
	g_Options = &options;
	std::ofstream(oldDir / "sub" / "file.bin") << "abc";
	std::ofstream(oldDir / "file.bin") << "xyz";

	NzbInfo nzbInfo;
	nzbInfo.SetId(1);
	nzbInfo.SetName("test");
	nzbInfo.SetDestDir(oldDir.string().c_str());
	nzbInfo.GetCompletedFiles()->emplace_back(1, "sub/file.bin", "", CompletedFile::cfSuccess, 0, false, "", "");
	nzbInfo.GetCompletedFiles()->emplace_back(2, "file.bin", "", CompletedFile::cfSuccess, 0, false, "", "");
	nzbInfo.SetDestDir(newDir.string().c_str());

	BOOST_CHECK(FileCompletion::MoveCompletedFiles(&nzbInfo, oldDir.string().c_str()));
	BOOST_CHECK_EQUAL(ReadWholeFile(newDir / "sub" / "file.bin"), "abc");
	BOOST_CHECK(!fs::exists(oldDir / "sub" / "file.bin"));
	BOOST_CHECK_EQUAL(ReadWholeFile(newDir / "file.bin"), "xyz");
	BOOST_CHECK(!fs::exists(oldDir / "file.bin"));
	BOOST_CHECK(!fs::exists(oldDir / "sub"));
	BOOST_CHECK(!fs::exists(oldDir));
	fs::remove_all(root);
}

// A name that leaves the destination, or a file that is gone, must not move anything.
BOOST_AUTO_TEST_CASE(ArticleWriter_MoveCompletedFilesRefusesUnsafeAndMissingNames)
{
	const fs::path root = fs::temp_directory_path() / "nzbget-article-writer-move-unsafe";
	fs::remove_all(root);
	const fs::path oldDir = root / "old";
	const fs::path newDir = root / "new" / "deep";
	fs::create_directories(oldDir);
	std::ofstream(root / "escape.bin") << "abc";
	const fs::path config = root / "nzbget.conf";
	WriteRenameConfig(config, root, false);
	OptionsGuard optionsGuard;
	Options options("nzbget", config.string().c_str(), true, nullptr, nullptr);
	g_Options = &options;

	NzbInfo nzbInfo;
	nzbInfo.SetId(1);
	nzbInfo.SetName("test");
	nzbInfo.GetCompletedFiles()->emplace_back(1, "../escape.bin", "", CompletedFile::cfSuccess, 0, false, "", "");
	nzbInfo.GetCompletedFiles()->emplace_back(2, "missing.bin", "", CompletedFile::cfSuccess, 0, false, "", "");
	nzbInfo.SetDestDir(newDir.string().c_str());

	BOOST_CHECK(FileCompletion::MoveCompletedFiles(&nzbInfo, oldDir.string().c_str()));
	BOOST_CHECK_EQUAL(ReadWholeFile(root / "escape.bin"), "abc");
	BOOST_CHECK(!fs::exists(root / "new" / "escape.bin"));
	BOOST_CHECK(!fs::exists(newDir / "missing.bin"));
	fs::remove_all(root);
}

BOOST_AUTO_TEST_CASE(ArticleWriter_RenameKeepsFileWhenNewDestinationIsBlocked)
{
	const fs::path root = fs::temp_directory_path() / "nzbget-article-writer-blocked";
	for (bool directWrite : {false, true})
	{
		for (bool cached : {false, true})
		{
			for (bool forced : {false, true})
			{
				CompleteFileAfterRename(root, directWrite, cached, true, Obstacle::BlockedDestination, forced);
			}
		}
	}
	fs::remove_all(root);
}

BOOST_AUTO_TEST_CASE(ArticleWriter_RenameKeepsExistingFileInNewDestination)
{
	const fs::path root = fs::temp_directory_path() / "nzbget-article-writer-occupied";
	for (bool directWrite : {false, true})
	{
		for (bool cached : {false, true})
		{
			for (bool forced : {false, true})
			{
				for (bool renameDuringCompletion : {false, true})
				{
					CompleteFileAfterRename(root, directWrite, cached, renameDuringCompletion, Obstacle::OccupiedTarget,
											forced);
				}
			}
		}
	}
	fs::remove_all(root);
}

// A file loaded from the saved state is completed in place with forceDirectWrite; without a rename it must stay in
// the destination directory.
BOOST_AUTO_TEST_CASE(ArticleWriter_ForcedDirectWriteCompletesInPlace)
{
	const fs::path root = fs::temp_directory_path() / "nzbget-article-writer-forced";
	fs::remove_all(root);
	const fs::path oldDir = root / "old";
	fs::create_directories(oldDir);

	const fs::path config = root / "nzbget.conf";
	WriteRenameConfig(config, root, false);

	OptionsGuard optionsGuard;
	Options options("nzbget", config.string().c_str(), true, nullptr, nullptr);
	g_Options = &options;
	ArticleCacheGuard cacheGuard;
	disk::OpenFiles openFiles;
	ArticleCache cache(openFiles);
	g_ArticleCache = &cache;
	TestDownloadQueue queue;

	NzbInfo nzbInfo;
	nzbInfo.SetId(1);
	nzbInfo.SetName("test");
	nzbInfo.SetDestDir(oldDir.string().c_str());

	FileInfo fileInfo;
	fileInfo.SetNzbInfo(&nzbInfo);
	fileInfo.SetId(1);
	fileInfo.SetFilename("file.bin");
	fileInfo.SetSize(3);
	fileInfo.SetSuccessArticles(1);
	fileInfo.SetOutputInitialized(true);
	fileInfo.SetForceDirectWrite(true);
	fileInfo.GetArticles()->push_back(std::make_unique<ArticleInfo>());
	ArticleInfo* article = fileInfo.GetArticles()->front().get();
	article->SetPartNumber(1);
	article->SetSize(3);
	article->SetStatus(ArticleInfo::aiFinished);
	std::ofstream(oldDir / "file.bin") << "abc";
	fileInfo.SetOutputFilename((oldDir / "file.bin").string());

	ArticleWriter writer(openFiles);
	writer.SetFileInfo(&fileInfo);
	writer.SetTarget(ArticleTargetSnapshot::Take(&fileInfo));
	writer.SetInfoName("test/file.bin");
	FileCompletion(writer).Run();

	BOOST_CHECK_EQUAL(fileInfo.GetOutputFilename(), (oldDir / "file.bin").string());
	BOOST_CHECK_EQUAL(ReadWholeFile(oldDir / "file.bin"), "abc");
	fs::remove_all(root);
}

// If the finished file cannot get its name, the queue must know the name it really has.
BOOST_AUTO_TEST_CASE(ArticleWriter_CompletionKeepsTheRealNameIfTheRenameFails)
{
	const fs::path root = fs::temp_directory_path() / "nzbget-article-writer-no-rename";
	fs::remove_all(root);
	const fs::path dir = root / "old";
	fs::create_directories(dir);

	const fs::path config = root / "nzbget.conf";
	WriteRenameConfig(config, root, true);

	OptionsGuard optionsGuard;
	Options options("nzbget", config.string().c_str(), true, nullptr, nullptr);
	g_Options = &options;
	ArticleCacheGuard cacheGuard;
	disk::OpenFiles openFiles;
	ArticleCache cache(openFiles);
	g_ArticleCache = &cache;
	TestDownloadQueue queue;

	NzbInfo nzbInfo;
	nzbInfo.SetId(1);
	nzbInfo.SetName("test");
	nzbInfo.SetDestDir(dir.string().c_str());

	FileInfo fileInfo;
	fileInfo.SetNzbInfo(&nzbInfo);
	fileInfo.SetId(1);
	fileInfo.SetFilename(std::string(300, 'x')); // no file system takes such a name
	fileInfo.SetSize(3);
	fileInfo.SetSuccessArticles(1);
	fileInfo.SetOutputInitialized(true);
	fileInfo.GetArticles()->push_back(std::make_unique<ArticleInfo>());
	ArticleInfo* article = fileInfo.GetArticles()->front().get();
	article->SetPartNumber(1);
	article->SetSize(3);
	article->SetStatus(ArticleInfo::aiFinished);
	std::ofstream(dir / "1.out.tmp") << "abc";
	fileInfo.SetOutputFilename((dir / "1.out.tmp").string());

	ArticleWriter writer(openFiles);
	writer.SetFileInfo(&fileInfo);
	writer.SetTarget(ArticleTargetSnapshot::Take(&fileInfo));
	writer.SetInfoName("test/file");
	FileCompletion(writer).Run();

	BOOST_CHECK_EQUAL(fileInfo.GetOutputFilename(), (dir / "1.out.tmp").string());
	BOOST_CHECK_EQUAL(ReadWholeFile(dir / "1.out.tmp"), "abc");
	fs::remove_all(root);
}

#ifdef WIN32
// Another program, e.g. a virus scanner, has the finished file open for a moment.
BOOST_AUTO_TEST_CASE(ArticleWriter_CompletionWaitsForAFileInUse)
{
	const fs::path root = fs::temp_directory_path() / "nzbget-article-writer-in-use";
	fs::remove_all(root);
	const fs::path dir = root / "old";
	fs::create_directories(dir);

	const fs::path config = root / "nzbget.conf";
	WriteRenameConfig(config, root, true);

	OptionsGuard optionsGuard;
	Options options("nzbget", config.string().c_str(), true, nullptr, nullptr);
	g_Options = &options;
	ArticleCacheGuard cacheGuard;
	disk::OpenFiles openFiles;
	ArticleCache cache(openFiles);
	g_ArticleCache = &cache;
	TestDownloadQueue queue;

	NzbInfo nzbInfo;
	nzbInfo.SetId(1);
	nzbInfo.SetName("test");
	nzbInfo.SetDestDir(dir.string().c_str());

	FileInfo fileInfo;
	fileInfo.SetNzbInfo(&nzbInfo);
	fileInfo.SetId(1);
	fileInfo.SetFilename("file.bin");
	fileInfo.SetSize(3);
	fileInfo.SetSuccessArticles(1);
	fileInfo.SetOutputInitialized(true);
	fileInfo.GetArticles()->push_back(std::make_unique<ArticleInfo>());
	ArticleInfo* article = fileInfo.GetArticles()->front().get();
	article->SetPartNumber(1);
	article->SetSize(3);
	article->SetStatus(ArticleInfo::aiFinished);
	std::ofstream(dir / "1.out.tmp") << "abc";
	fileInfo.SetOutputFilename((dir / "1.out.tmp").string());

	std::promise<void> opened;
	std::thread scanner([&]
	{
		// FILE_SHARE_READ only: the file cannot be renamed
		const HANDLE handle = CreateFileW((dir / "1.out.tmp").wstring().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
			OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		opened.set_value();
		std::this_thread::sleep_for(std::chrono::milliseconds(500));
		CloseHandle(handle);
	});
	opened.get_future().wait();

	ArticleWriter writer(openFiles);
	writer.SetFileInfo(&fileInfo);
	writer.SetTarget(ArticleTargetSnapshot::Take(&fileInfo));
	writer.SetInfoName("test/file.bin");
	FileCompletion(writer).Run();
	scanner.join();

	BOOST_CHECK_EQUAL(fileInfo.GetOutputFilename(), (dir / "file.bin").string());
	BOOST_CHECK_EQUAL(ReadWholeFile(dir / "file.bin"), "abc");
	fs::remove_all(root);
}
#endif

// The completion registration moves an output that was left behind when the NZB was renamed in between.
BOOST_AUTO_TEST_CASE(ArticleWriter_MoveOutputToDestDirFollowsRenamedNzb)
{
	const fs::path root = fs::temp_directory_path() / "nzbget-article-writer-move-output";
	fs::remove_all(root);
	const fs::path oldDir = root / "old";
	const fs::path newDir = root / "new";
	fs::create_directories(oldDir);
	std::ofstream(oldDir / "file.bin") << "abc";

	NzbInfo nzbInfo;
	nzbInfo.SetId(1);
	nzbInfo.SetName("test");
	nzbInfo.SetDestDir(newDir.string().c_str());
	FileInfo fileInfo;
	fileInfo.SetNzbInfo(&nzbInfo);
	fileInfo.SetFilename("file.bin");
	fileInfo.SetOutputFilename((oldDir / "file.bin").string());

	BOOST_CHECK(FileCompletion::MoveOutputToDestDir(&fileInfo));
	BOOST_CHECK_EQUAL(fileInfo.GetOutputFilename(), (newDir / "file.bin").string());
	BOOST_CHECK_EQUAL(ReadWholeFile(newDir / "file.bin"), "abc");
	BOOST_CHECK(!fs::exists(oldDir / "file.bin"));
	BOOST_CHECK(!fs::exists(oldDir));
	fs::remove_all(root);
}

BOOST_AUTO_TEST_SUITE_END()
