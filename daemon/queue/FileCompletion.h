/*
 *  This file is part of nzbget. See <https://nzbget.com>.
 *
 *  Copyright (C) 2014-2019 Andrey Prygunkov <hugbug@users.sourceforge.net>
 *  Copyright (C) 2024-2026 Denis <denis@nzbget.com>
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


#ifndef FILECOMPLETION_H
#define FILECOMPLETION_H

#include "ArticleWriter.h"

/// Receives the output handle of a completed file. Its last reference must die off the queue strand, so the
/// receiver closes the file elsewhere. Null when the file had no open handle.
using OutputReleaser = std::function<void(std::shared_ptr<disk::PositionalFile>)>;

/// What the disk phase did. The queue strand applies it to the file (ApplyResult), so the disk phase never writes
/// queue-owned state.
struct CompletionResult
{
	struct Line
	{
		Message::EKind kind;
		std::string text;
	};
	std::vector<Line> messages;
	int failedArticles = 0; // articles whose bytes did not reach the output: failed, not successful
	bool failAll = false;
	bool clearOutputName = false;
	bool skipWrite = false;
	bool committed = false;
	uint32 crc = 0;
	std::string infoName;
	std::string filename;
	std::string nzbDestDir;
	std::string finalOutputPath;
};

/// The file state the disk phase reads, copied on the queue strand. It holds no pointer into the queue: the cached
/// segments are moved in, so the disk phase owns them. Runs on a disk lane.
class CompletionJob
{
public:
	CompletionJob(CompletionJob&&) = default;
	CompletionJob& operator=(CompletionJob&&) = default;
	~CompletionJob();

	/// Runs the disk steps and returns what they did. The releaser is called on this thread.
	CompletionResult RunDisk(disk::OpenFiles& openFiles, const OutputReleaser& releaseOutput);

	// Test seam: runs one step on this thread. The result is what ApplyResult takes.
	uint32 ProcessArticles(DiskFile& outfile,
						std::string_view infoFilename,
						std::string_view finalOutputPath,
						bool directWrite);
	const CompletionResult& Result() const { return m_result; }

private:
	friend class FileCompletion;

	struct Article
	{
		ArticleInfo::EStatus status;
		int partNumber;
		int64 segmentOffset;
		int segmentSize;
		uint32 crc;
		std::string resultFilename;
		std::unique_ptr<SegmentData> segment;
	};

	CompletionJob() = default;

	struct OutputPaths
	{
		std::string finalPath;
		std::string tempPath;
	};
	void Report(Message::EKind kind, const char* format, ...);
	void RunSteps(disk::OpenFiles& openFiles, const OutputReleaser& releaseOutput);
	void LogStartMessage(std::string_view infoFilename, bool directWrite, bool cached);
	std::optional<OutputPaths> SetupOutputFile(DiskFile &outfile,
											std::string_view destDir,
											std::string_view filename,
											bool directWrite,
											bool cached);
	bool CommitDiskFile(disk::OpenFiles& openFiles,
						DiskFile& outfile,
						std::string_view tempDestPath,
						std::string_view finalOutputPath,
						bool directWrite,
						const OutputReleaser& releaseOutput);
	void CleanupOldData(bool directWrite,
						std::string_view nzbDestDir,
						std::string_view finalOutputPath);
	bool GetSkipDiskWrite() const;

	int fileId = 0;
	int articleCount = 0;
	int successArticles = 0;
	bool cached = false;
	bool hardLinked = false;
	bool directWrite = false;
	std::string infoName;
	std::string filename;
	std::string nzbDestDir;
	std::string outputFilename;
	ArticleTargetSnapshot target;
	network::nntp::ArticleFormat format = network::nntp::ArticleFormat::Unknown;
	std::vector<Article> articles;
	CompletionResult m_result;
};

/// The strand side of a file completion: copies the file state, applies the disk result, and runs post-processing.
/// It copies the writer's file state at construction, so it does not read the writer later.
class FileCompletion
{
public:
	explicit FileCompletion(ArticleWriter& writer);

	/// Copies the file state under DownloadQueue::Guard and moves the cached segments out, under the cache flush guard.
	CompletionJob Snapshot();
	/// Applies a disk result to the file: counters, output name, the completion status line, post-processing.
	void ApplyResult(const CompletionResult& result);
	/// Snapshot, RunDisk and ApplyResult on this thread. The queue uses the three steps on a disk lane.
	void Run(const OutputReleaser& releaseOutput);
	static bool MoveCompletedFiles(NzbInfo* nzbInfo, const char* oldDestDir);
	static bool MoveOutputToDestDir(FileInfo* fileInfo);

private:
	void ReportCompletionStatus(std::string_view infoFilename);
	void HandlePostProcessing(uint32 crc,
							std::string_view currentPath,
							std::string_view originalFilename,
							std::string_view nzbDestDir);

	disk::OpenFiles& m_openFiles;
	FileInfo* m_fileInfo;
	ArticleTargetSnapshot m_target;
	std::string m_outputFilename;
	network::nntp::ArticleFormat m_format;
};

#endif
