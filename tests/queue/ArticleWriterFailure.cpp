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
#include <fstream>
#include <thread>

#include "ArticleWriter.h"
#include "FileCompletion.h"
#include "DownloadInfo.h"
#include "Options.h"
#include "TestSupport.h"

BOOST_AUTO_TEST_SUITE(QueueTest)

namespace
{

void WriteFile(const fs::path& path, const char* content)
{
	std::ofstream out(path, std::ios::binary);
	out << content;
}

// Adds a finished article whose bytes sit in its result file, as a non-cached article does.
void AddFinishedArticle(FileInfo& fileInfo, const fs::path& result)
{
	fileInfo.GetArticles()->push_back(std::make_unique<ArticleInfo>());
	ArticleInfo* article = fileInfo.GetArticles()->back().get();
	article->SetPartNumber(1);
	article->SetSize(3);
	article->SetSegmentOffset(0);
	article->SetSegmentSize(3);
	article->SetStatus(ArticleInfo::aiFinished);
	article->SetResultFilename(result.string().c_str());
}

class InMemorySegment final : public SegmentData
{
public:
	explicit InMemorySegment(std::string content) : m_content(std::move(content)) {}
	char* GetData() override { return m_content.data(); }

private:
	std::string m_content;
};

// Writes an options file that selects plain disk assembly, and returns it.
fs::path WriteConfig(const fs::path& root)
{
	const fs::path config = root / "nzbget.conf";
	std::ofstream out(config);
	out << "MainDir=" << root.string() << "\n"
		<< "DirectWrite=no\n"
		<< "ArticleCache=0\n"
		<< "WriteBuffer=0\n"
		<< "RawArticle=no\n"
		<< "DupeCheck=no\n";
	return config;
}

} // namespace

// A write the disk refuses is no verdict on the article: nothing is counted.
BOOST_AUTO_TEST_CASE(ArticleWriter_FailedOutputWriteCountsNothing)
{
	const fs::path root = fs::temp_directory_path() / "nzbget-article-writer-failure-write";
	fs::remove_all(root);
	fs::create_directories(root);

	OptionsGuard optionsGuard;
	Options options("nzbget", WriteConfig(root).string().c_str(), true, nullptr, nullptr);
	g_Options = &options;
	TestDownloadQueue queue;

	NzbInfo nzbInfo;
	nzbInfo.SetId(1);
	nzbInfo.SetName("test");
	nzbInfo.SetDestDir(root.string().c_str());

	FileInfo fileInfo;
	fileInfo.SetNzbInfo(&nzbInfo);
	fileInfo.SetId(1);
	fileInfo.SetFilename("file.bin");
	fileInfo.SetSize(3);
	fileInfo.SetTotalArticles(1);
	fileInfo.SetSuccessArticles(1);
	const fs::path result = root / "1.out";
	WriteFile(result, "abc");
	AddFinishedArticle(fileInfo, result);

	// Opened read-only: every write to it fails.
	const fs::path output = root / "file.bin.tmp";
	WriteFile(output, "");
	DiskFile outfile;
	BOOST_REQUIRE(outfile.Open(output.string().c_str(), DiskFile::omRead));

	disk::OpenFiles openFiles;
	ArticleWriter writer(openFiles);
	writer.SetFileInfo(&fileInfo);
	FileCompletion completion(writer);
	CompletionJob job = completion.Snapshot();
	job.ProcessArticles(outfile, "test/file.bin [1/1]", (root / "file.bin").string(), false);
	completion.ApplyResult(job.Result());

	BOOST_CHECK(job.Result().diskFailed);
	BOOST_CHECK_EQUAL(fileInfo.GetSuccessArticles(), 1);
	BOOST_CHECK_EQUAL(fileInfo.GetFailedArticles(), 0);
}

// A result file that opens but cannot be read must not be copied as an empty article.
BOOST_AUTO_TEST_CASE(ArticleWriter_UnreadableResultCountsArticleAsFailed)
{
	const fs::path root = fs::temp_directory_path() / "nzbget-article-writer-failure-read";
	fs::remove_all(root);
	fs::create_directories(root);

	OptionsGuard optionsGuard;
	Options options("nzbget", WriteConfig(root).string().c_str(), true, nullptr, nullptr);
	g_Options = &options;
	TestDownloadQueue queue;

	NzbInfo nzbInfo;
	nzbInfo.SetId(1);
	nzbInfo.SetName("test");
	nzbInfo.SetDestDir(root.string().c_str());

	FileInfo fileInfo;
	fileInfo.SetNzbInfo(&nzbInfo);
	fileInfo.SetId(1);
	fileInfo.SetFilename("file.bin");
	fileInfo.SetSize(3);
	fileInfo.SetTotalArticles(1);
	fileInfo.SetSuccessArticles(1);
	// A directory opens for reading on POSIX, but every read on it fails.
	const fs::path result = root / "1.out";
	fs::create_directories(result);
	AddFinishedArticle(fileInfo, result);

	const fs::path output = root / "file.bin.tmp";
	WriteFile(output, "");
	DiskFile outfile;
	BOOST_REQUIRE(outfile.Open(output.string().c_str(), DiskFile::omWrite));

	disk::OpenFiles openFiles;
	ArticleWriter writer(openFiles);
	writer.SetFileInfo(&fileInfo);
	FileCompletion completion(writer);
	CompletionJob job = completion.Snapshot();
	job.ProcessArticles(outfile, "test/file.bin [1/1]", (root / "file.bin").string(), false);
	completion.ApplyResult(job.Result());

	BOOST_CHECK_EQUAL(fileInfo.GetSuccessArticles(), 0);
	BOOST_CHECK_EQUAL(fileInfo.GetFailedArticles(), 1);
}

// An output directory that cannot be created is the disk's failure, not the articles'.
BOOST_AUTO_TEST_CASE(ArticleWriter_UnusableDestinationCountsNothing)
{
	const fs::path root = fs::temp_directory_path() / "nzbget-article-writer-failure-dest";
	fs::remove_all(root);
	fs::create_directories(root);

	OptionsGuard optionsGuard;
	Options options("nzbget", WriteConfig(root).string().c_str(), true, nullptr, nullptr);
	g_Options = &options;
	TestDownloadQueue queue;

	// A regular file in place of a directory: the destination below it cannot be created.
	const fs::path blocker = root / "blocker";
	WriteFile(blocker, "x");

	NzbInfo nzbInfo;
	nzbInfo.SetId(1);
	nzbInfo.SetName("test");
	nzbInfo.SetDestDir((blocker / "inter").string().c_str());

	FileInfo fileInfo;
	fileInfo.SetNzbInfo(&nzbInfo);
	fileInfo.SetId(1);
	fileInfo.SetFilename("file.bin");
	fileInfo.SetSize(3);
	fileInfo.SetTotalArticles(1);
	fileInfo.SetSuccessArticles(1);
	const fs::path result = root / "1.out";
	WriteFile(result, "abc");
	AddFinishedArticle(fileInfo, result);

	disk::OpenFiles openFiles;
	ArticleWriter writer(openFiles);
	writer.SetFileInfo(&fileInfo);
	FileCompletion(writer).Run();

	BOOST_CHECK_EQUAL(fileInfo.GetSuccessArticles(), 1);
	BOOST_CHECK_EQUAL(fileInfo.GetFailedArticles(), 0);
}

// A cached article whose bytes cannot be written to the output must not count as written.
BOOST_AUTO_TEST_CASE(ArticleWriter_FailedCachedWriteCountsNothing)
{
	const fs::path root = fs::temp_directory_path() / "nzbget-article-writer-failure-cached";
	fs::remove_all(root);
	fs::create_directories(root);

	OptionsGuard optionsGuard;
	Options options("nzbget", WriteConfig(root).string().c_str(), true, nullptr, nullptr);
	g_Options = &options;
	TestDownloadQueue queue;

	NzbInfo nzbInfo;
	nzbInfo.SetId(1);
	nzbInfo.SetName("test");
	nzbInfo.SetDestDir(root.string().c_str());

	FileInfo fileInfo;
	fileInfo.SetNzbInfo(&nzbInfo);
	fileInfo.SetId(1);
	fileInfo.SetFilename("file.bin");
	fileInfo.SetSize(3);
	fileInfo.SetTotalArticles(1);
	fileInfo.SetSuccessArticles(1);
	AddFinishedArticle(fileInfo, root / "1.out");
	fileInfo.GetArticles()->back()->AttachSegment(std::make_unique<InMemorySegment>("abc"), 0, 3);

	// Opened read-only: every write to it fails.
	const fs::path output = root / "file.bin.tmp";
	WriteFile(output, "");
	DiskFile outfile;
	BOOST_REQUIRE(outfile.Open(output.string().c_str(), DiskFile::omRead));

	disk::OpenFiles openFiles;
	ArticleWriter writer(openFiles);
	writer.SetFileInfo(&fileInfo);
	FileCompletion completion(writer);
	CompletionJob job = completion.Snapshot();
	job.ProcessArticles(outfile, "test/file.bin [1/1]", (root / "file.bin").string(), false);
	completion.ApplyResult(job.Result());

	BOOST_CHECK(job.Result().diskFailed);
	BOOST_CHECK_EQUAL(fileInfo.GetSuccessArticles(), 1);
	BOOST_CHECK_EQUAL(fileInfo.GetFailedArticles(), 0);
}

// An article behind a gap that cannot be filled releases its cached bytes and never shifts into the gap.
BOOST_AUTO_TEST_CASE(ArticleWriter_UnfillableGapCountsNothing)
{
	const fs::path root = fs::temp_directory_path() / "nzbget-article-writer-failure-gap";
	fs::remove_all(root);
	fs::create_directories(root);

	OptionsGuard optionsGuard;
	Options options("nzbget", WriteConfig(root).string().c_str(), true, nullptr, nullptr);
	g_Options = &options;
	TestDownloadQueue queue;

	NzbInfo nzbInfo;
	nzbInfo.SetId(1);
	nzbInfo.SetName("test");
	nzbInfo.SetDestDir(root.string().c_str());

	FileInfo fileInfo;
	fileInfo.SetNzbInfo(&nzbInfo);
	fileInfo.SetId(1);
	fileInfo.SetFilename("file.bin");
	fileInfo.SetSize(6);
	fileInfo.SetTotalArticles(1);
	fileInfo.SetSuccessArticles(1);
	AddFinishedArticle(fileInfo, root / "1.out");
	ArticleInfo* article = fileInfo.GetArticles()->back().get();
	article->SetSegmentOffset(3);
	article->AttachSegment(std::make_unique<InMemorySegment>("abc"), 3, 3);

	// Empty and opened read-only: the gap before offset 3 cannot be written.
	const fs::path output = root / "file.bin.tmp";
	WriteFile(output, "");
	DiskFile outfile;
	BOOST_REQUIRE(outfile.Open(output.string().c_str(), DiskFile::omRead));

	disk::OpenFiles openFiles;
	ArticleWriter writer(openFiles);
	writer.SetFileInfo(&fileInfo);
	FileCompletion completion(writer);
	CompletionJob job = completion.Snapshot();
	job.ProcessArticles(outfile, "test/file.bin [1/1]", (root / "file.bin").string(), false);
	completion.ApplyResult(job.Result());

	BOOST_CHECK(job.Result().diskFailed);
	BOOST_CHECK_EQUAL(fileInfo.GetSuccessArticles(), 1);
	BOOST_CHECK_EQUAL(fileInfo.GetFailedArticles(), 0);
	BOOST_CHECK(article->GetSegmentContent() == nullptr);
}

// Applying a disk result mutates file state visible to RPC threads, so it must wait for the queue guard.
BOOST_AUTO_TEST_CASE(FileCompletion_ApplyResultWaitsForQueueGuard)
{
	const fs::path root = fs::temp_directory_path() / "nzbget-article-writer-failure-guard";
	fs::remove_all(root);
	fs::create_directories(root);

	OptionsGuard optionsGuard;
	Options options("nzbget", WriteConfig(root).string().c_str(), true, nullptr, nullptr);
	g_Options = &options;
	TestDownloadQueue queue;

	NzbInfo nzbInfo;
	nzbInfo.SetId(1);
	nzbInfo.SetName("test");
	nzbInfo.SetDestDir(root.string().c_str());

	FileInfo fileInfo;
	fileInfo.SetNzbInfo(&nzbInfo);
	fileInfo.SetId(1);
	fileInfo.SetFilename("file.bin");
	fileInfo.SetSize(3);
	fileInfo.SetTotalArticles(1);
	fileInfo.SetSuccessArticles(1);
	fileInfo.SetPartialChanged(true);

	disk::OpenFiles openFiles;
	ArticleWriter writer(openFiles);
	writer.SetFileInfo(&fileInfo);
	FileCompletion completion(writer);

	CompletionResult result;
	result.failedArticles = 1;
	result.infoName = "test/file.bin [1/1]";

	std::atomic<bool> started{false};
	std::thread applier;
	{
		GuardedDownloadQueue guard = DownloadQueue::Guard();
		applier = std::thread(
			[&]
			{
				started.store(true);
				completion.ApplyResult(result);
			});
		while (!started.load())
		{
			std::this_thread::yield();
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(150));
		BOOST_CHECK_EQUAL(fileInfo.GetSuccessArticles(), 1);
		BOOST_CHECK_EQUAL(fileInfo.GetFailedArticles(), 0);
		BOOST_CHECK(fileInfo.GetPartialChanged());
	}
	applier.join();

	BOOST_CHECK_EQUAL(fileInfo.GetSuccessArticles(), 0);
	BOOST_CHECK_EQUAL(fileInfo.GetFailedArticles(), 1);
	BOOST_CHECK(!fileInfo.GetPartialChanged());
}

BOOST_AUTO_TEST_SUITE_END()
