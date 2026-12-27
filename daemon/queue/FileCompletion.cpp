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


#include "nzbget.h"

#include "FileCompletion.h"
#include "ArticleCache.h"
#include "FileSystem.h"
#include "Log.h"
#include "OpenFiles.h"
#include "Options.h"
#include "Util.h"

#include <cstdarg>

namespace
{

// Appends from to to. False when a read or a write fails, so the output may have lost bytes. A short read that is
// not an error is the end of the file.
bool AppendFile(DiskFile& from, DiskFile& to, CharBuffer& buffer)
{
	int64_t cnt = buffer.Size();
	bool written = true;
	while (written && cnt == buffer.Size())
	{
		cnt = from.Read(buffer, buffer.Size());
		written = to.Write(buffer, cnt) == cnt;
	}
	return written && !from.Error();
}

// A file whose output cannot be trusted completes as failed: every article that is not missing counts as failed.
// Its bytes move to the failed size as well, so the file's completed statistics match its status.
void FailAllArticles(FileInfo* fileInfo)
{
	fileInfo->SetFailedArticles(fileInfo->GetTotalArticles() - fileInfo->GetMissedArticles());
	fileInfo->SetSuccessArticles(0);
	fileInfo->SetFailedSize(fileInfo->GetFailedSize() + fileInfo->GetSuccessSize());
	fileInfo->SetSuccessSize(0);
}

// Gives a file its final name. On Windows a virus scanner often opens a file as soon as it was written, and it cannot be
// renamed until that is done. No lock is held here, so waiting only delays the next files on this disk thread.
bool MoveWrittenFile(const char* from, const char* to)
{
	bool moved = FileSystem::MoveFile(from, to);
#ifdef WIN32
	constexpr int ATTEMPTS = 20;
	for (int attempt = 0; !moved && errno == EACCES && attempt < ATTEMPTS; ++attempt)
	{
		Util::Sleep(150);
		moved = FileSystem::MoveFile(from, to);
	}
#endif
	return moved;
}

} // namespace

CompletionJob::~CompletionJob() = default;

void CompletionJob::Report(Message::EKind kind, const char* format, ...)
{
	char text[1024];
	va_list args;
	va_start(args, format);
	vsnprintf(text, sizeof(text), format, args);
	va_end(args);
	m_result.messages.push_back({text, kind});
}

bool CompletionJob::GetSkipDiskWrite() const { return target.skipDiskWrite || g_Options->GetSkipWrite(); }

CompletionResult CompletionJob::RunDisk(disk::OpenFiles& openFiles)
{
	m_result.infoName = infoName;
	m_result.filename = filename;
	m_result.nzbDestDir = nzbDestDir;
	try
	{
		RunSteps(openFiles);
	}
	catch (const std::exception& e)
	{
		// The tail must still run: a file that stays in flight never completes, and a lost tail blocks the drain.
		m_result.failAll = true;
		try
		{
			Report(Message::mkError, "Could not complete %s: %s", infoName.c_str(), e.what());
		}
		catch (...)
		{
		}
	}
	catch (...)
	{
		m_result.failAll = true;
	}
	return std::move(m_result);
}

void CompletionJob::RunSteps(disk::OpenFiles& openFiles)
{
	debug("Completing file parts");
	debug("ArticleFilename: %s", filename.c_str());
	LogStartMessage(infoName, directWrite, cached);

	// 2. Return if no successful articles
	if (successArticles == 0)
	{
		detail("Skipping file parts completion for %s: no successful articles", infoName.c_str());
		if (!GetSkipDiskWrite())
		{
			CleanupOldData(directWrite, nzbDestDir, "");
		}
		return;
	}

	// 3. Skip all filesystem work when SkipWrite is active
	if (GetSkipDiskWrite())
	{
		m_result.skipWrite = true;
		return;
	}

	// 4. Prepare directory
	CString errmsg;
	if (!FileSystem::ForceDirectories(nzbDestDir.c_str(), errmsg))
	{
		Report(Message::mkError, "Could not create directory %s: %s", nzbDestDir.c_str(), *errmsg);
		m_result.diskFailed = true;
		return;
	}

	// 5. Setup output file
	DiskFile outfile;
	auto pathsOpt = SetupOutputFile(outfile, nzbDestDir, filename, directWrite, cached);
	if (!pathsOpt)
	{
		// An unsafe name is the file's own fault; anything else is the disk's.
		m_result.failAll = !m_result.diskFailed;
		return;
	}

	const auto& [finalOutputPath, tempDestPath] = *pathsOpt;

	// 6. Process data (Write/Join/Move Articles)
	m_result.crc = ProcessArticles(outfile, infoName, finalOutputPath, directWrite);

	// 7. Finalize file (Close & Move Temp to Final)
	const bool committed =
		!m_result.diskFailed && CommitDiskFile(openFiles, outfile, tempDestPath, finalOutputPath, directWrite);
	if (!committed)
	{
		// The owner downloads the file again, so the parts are its to discard.
		m_result.diskFailed = true;
		outfile.Close();
		if (!directWrite)
		{
			FileSystem::DeleteFile(tempDestPath.data());
		}
		return;
	}

	// 8. Cleanup (Delete parts or old dirs)
	const bool renamed = CleanupOldData(directWrite, nzbDestDir, finalOutputPath);

	// 9. Post Processing (Renames, Hardlinks, Moves) runs on the executor; a file that was not committed has nothing to process
	m_result.committed = committed;
	// Without the final name the data is still complete. It must be known where it is, or the file would be missing later.
	m_result.finalOutputPath = renamed ? finalOutputPath : outputFilename;
	return;
}

void CompletionJob::LogStartMessage(std::string_view infoFilename, bool directWrite, bool cached)
{
	if (g_Options->GetRawArticle())
	{
		detail("Moving articles for %s", infoFilename.data());
	}
	else if (directWrite && cached)
	{
		detail("Writing articles for %s", infoFilename.data());
	}
	else if (directWrite)
	{
		detail("Checking articles for %s", infoFilename.data());
	}
	else
	{
		detail("Joining articles for %s", infoFilename.data());
	}
}

std::optional<CompletionJob::OutputPaths>
CompletionJob::SetupOutputFile(DiskFile &outfile,
							std::string_view destDir,
							std::string_view filename,
							bool directWrite,
							bool cached)
{
	OutputPaths paths;
	if (target.forceDirectWrite)
	{
		// Same place as QueueCoordinator::LoadPartialState records for a file loaded from the saved state. A different
		// file already there is kept: the move at the end must not overwrite it.
		if (!FileSystem::IsSafeRelativePath(filename))
		{
			Report(Message::mkError, "Could not create file %s: unsafe path", std::string(filename).c_str());
			return std::nullopt;
		}
		std::string normalized(filename);
#ifdef WIN32
		FileSystem::NormalizePathSeparators(normalized.data());
#endif
		paths.finalPath = std::string(destDir) + PATH_SEPARATOR + normalized;
		if (!FileSystem::SameFilename(outputFilename.c_str(), paths.finalPath.c_str()) &&
			FileSystem::FileExists(paths.finalPath.c_str()))
		{
			CString unique = FileSystem::MakeUniqueFilename(destDir.data(), filename.data());
			if (unique.Empty())
			{
				Report(Message::mkError, "Could not create file %s: unsafe path", std::string(filename).c_str());
				return std::nullopt;
			}
			paths.finalPath = unique.Str();
		}
	}
	else
	{
		CString unique = FileSystem::MakeUniqueFilename(destDir.data(), filename.data());
		if (unique.Empty())
		{
			Report(Message::mkError, "Could not create file %s: unsafe path", std::string(filename).c_str());
			return std::nullopt;
		}
		paths.finalPath = unique.Str();
	}

	// A renamed file may carry subdirectories in its name; every scenario below writes or moves into them.
	CString errmsg;
	if (!FileSystem::ForceDirectories(FileSystem::SplitPathAndFilename(paths.finalPath).first.c_str(), errmsg))
	{
		Report(Message::mkError, "Could not create directory for %s: %s", paths.finalPath.c_str(), *errmsg);
		m_result.diskFailed = true;
		return std::nullopt;
	}

	paths.tempPath = paths.finalPath + ".tmp";

	// Scenario A: Standard Assembly (Write to .tmp)
	if (!g_Options->GetRawArticle() && !directWrite)
	{
		FileSystem::DeleteFile(paths.tempPath.c_str());
		if (!outfile.Open(paths.tempPath.c_str(), DiskFile::omWrite))
		{
			Report(Message::mkError, "Could not create file %s: %s", paths.tempPath.c_str(), *FileSystem::GetLastErrorMessage());
			m_result.diskFailed = true;
			return std::nullopt;
		}
	}
	// Scenario B: Direct Write (Append/Modify existing)
	else if (directWrite && cached)
	{
		if (!outfile.Open(outputFilename.c_str(), DiskFile::omReadWrite))
		{
			Report(Message::mkError, "Could not open file %s: %s",
				outputFilename.c_str(), *FileSystem::GetLastErrorMessage());
			m_result.diskFailed = true;
			return std::nullopt;
		}
		paths.tempPath = outputFilename;
	}
	// Scenario C: Raw Mode (Directory creation)
	else if (g_Options->GetRawArticle())
	{
		FileSystem::DeleteFile(paths.tempPath.c_str());
		if (!FileSystem::CreateDirectory(paths.finalPath.c_str()))
		{
			Report(Message::mkError, "Could not create directory %s: %s",
				paths.finalPath.c_str(), *FileSystem::GetLastErrorMessage());
			m_result.diskFailed = true;
			return std::nullopt;
		}
	}

	if (outfile.Active())
	{
		ArticleWriter::SetWriteBuffer(outfile, 0);
	}

	return paths;
}

uint32 CompletionJob::ProcessArticles(DiskFile& outfile,
							std::string_view infoFilename,
							std::string_view finalOutputPath,
							bool directWrite)
{
	uint32 crc = 0;
	CharBuffer buffer;
	bool firstArticle = true;

	if (!g_Options->GetRawArticle() && !directWrite)
	{
		buffer.Reserve(1024 * 64);
	}

	for (Article& article : articles)
	{
		if (article.status != ArticleInfo::aiFinished) continue;

		// 1. Fill gaps (Direct Write)
		if (!g_Options->GetRawArticle() && !directWrite && article.segmentOffset > -1 &&
			article.segmentOffset > outfile.Position() && outfile.Position() > -1)
		{
			memset(buffer, 0, static_cast<size_t>(buffer.Size()));
			if (!GetSkipDiskWrite())
			{
				while (article.segmentOffset > outfile.Position() && outfile.Position() > -1 &&
					outfile.Write(buffer, std::min((article.segmentOffset - outfile.Position()), static_cast<int64_t>(buffer.Size()))));
				// A gap left unfilled would shift this article's bytes to the wrong offset, so the article fails instead.
				if (article.segmentOffset > outfile.Position())
				{
					m_result.diskFailed = true;
					Report(Message::mkError, "Could not fill gap before article for %s [%i/%i]: %s",
						infoFilename.data(), article.partNumber, articleCount, *FileSystem::GetLastErrorMessage());
					break;
				}
			}
		}

		// 2. Write Content (Cached or Disk)
		if (article.segment)
		{
			if (!GetSkipDiskWrite())
			{
				outfile.Seek(article.segmentOffset);
				if (outfile.Write(article.segment->GetData(), article.segmentSize) != article.segmentSize)
				{
					m_result.diskFailed = true;
					Report(Message::mkError, "Could not write article for %s [%i/%i]: %s",
						infoFilename.data(), article.partNumber, articleCount, *FileSystem::GetLastErrorMessage());
					break;
				}
			}
			article.segment.reset();
		}
		else if (!g_Options->GetRawArticle() && !directWrite && !GetSkipDiskWrite())
		{
			// Read from partial file and append to outfile
			DiskFile infile;
			const bool opened =
				!article.resultFilename.empty() && infile.Open(article.resultFilename.c_str(), DiskFile::omRead);
			if (!opened || !AppendFile(infile, outfile, buffer))
			{
				Report(Message::mkError, "Could not copy file %s for %s [%i/%i]",
					article.resultFilename.c_str(), infoFilename.data(), article.partNumber, articleCount);
				// A part that cannot be read is the article's failure; a refused write is the disk's.
				if (!opened || infile.Error())
				{
					m_result.failedArticles++;
				}
				else
				{
					m_result.diskFailed = true;
					break;
				}
			}
		}
		else if (g_Options->GetRawArticle())
		{
			// Move raw files
			BString<1024> dstFileName("%s%c%03i", finalOutputPath.data(), PATH_SEPARATOR, article.partNumber);
			if (!FileSystem::MoveFile(article.resultFilename.c_str(), dstFileName))
			{
				Report(Message::mkError, "Could not move file %s to %s: %s",
					article.resultFilename.c_str(), *dstFileName, *FileSystem::GetLastErrorMessage());
				m_result.diskFailed = true;
				break;
			}
		}

		// 3. Calculate CRC
		if (format == network::nntp::ArticleFormat::Yenc)
		{
			crc = firstArticle ? article.crc : Crc32::Combine(crc, article.crc, static_cast<uint32_t>(article.segmentSize));
			firstArticle = false;
		}
	}

	buffer.Clear();
	return crc;
}

bool CompletionJob::CommitDiskFile(disk::OpenFiles& openFiles,
						DiskFile& outfile,
						std::string_view tempDestPath,
						std::string_view finalOutputPath,
						bool directWrite)
{
	// The file is about to be renamed; the registry must not keep writing to the old name. Close the released
	// handle here, on the disk worker, before the rename.
	std::shared_ptr<disk::PositionalFile> released = openFiles.Release(fileId);
	if (released && !released->Close())
	{
		CString errmsg = FileSystem::GetLastErrorMessage();
		Report(Message::mkError, "Could not close output file: %s", errmsg ? *errmsg : "");
		return false;
	}
	if (!outfile.Active()) return true;

	// A close that fails means buffered bytes never reached the file, so it cannot be completed.
	if (!outfile.Close())
	{
		Report(Message::mkError, "Could not write file %s: %s", tempDestPath.data(), *FileSystem::GetLastErrorMessage());
		return false;
	}

	if (!directWrite && !MoveWrittenFile(tempDestPath.data(), finalOutputPath.data()))
	{
		Report(Message::mkError, "Could not move file %s to %s: %s",
			tempDestPath.data(), finalOutputPath.data(), *FileSystem::GetLastErrorMessage());
		return false;
	}
	return true;
}

bool CompletionJob::CleanupOldData(bool directWrite,
						std::string_view nzbDestDir,
						std::string_view finalOutputPath)
{
	bool renamed = true;
	if (directWrite)
	{
		if (!finalOutputPath.empty())
		{
			bool sameFilename = FileSystem::SameFilename(outputFilename.c_str(), finalOutputPath.data());
			if (!sameFilename && !MoveWrittenFile(outputFilename.c_str(), finalOutputPath.data()))
			{
				renamed = false;
				Report(Message::mkError, "Could not move file %s to %s: %s",
					outputFilename.c_str(), finalOutputPath.data(), *FileSystem::GetLastErrorMessage());
			}
		}
		else
		{
			if (FileSystem::FileExists(outputFilename.c_str()))
			{
				FileSystem::DeleteFile(outputFilename.c_str());
			}
		}

		// Clean up old directory if empty
		const size_t len = nzbDestDir.size();
		if (!(!strncmp(nzbDestDir.data(), outputFilename.c_str(), len) &&
			(outputFilename[len] == PATH_SEPARATOR || outputFilename[len] == ALT_PATH_SEPARATOR)))
		{
			debug("Checking old dir for: %s", outputFilename.c_str());
			BString<1024> oldDestDir;
			oldDestDir.Set(outputFilename.c_str(), static_cast<int>(FileSystem::BaseFileName(outputFilename.c_str()) - outputFilename.c_str()));
			if (FileSystem::DirEmpty(oldDestDir))
			{
				debug("Deleting old dir: %s", *oldDestDir);
				FileSystem::RemoveDirectory(oldDestDir);
			}
		}
	}
	else
	{
		// Delete partial files
		for (const Article& article : articles)
		{
			if (!article.resultFilename.empty())
			{
				FileSystem::DeleteFile(article.resultFilename.c_str());
			}
		}
	}

	if (finalOutputPath.empty() && hardLinked && Util::EmptyStr(g_Options->GetInterDir()))
	{
		if (FileSystem::DeleteFile(outputFilename.c_str()))
		{
			m_result.clearOutputName = true;
		}
	}
	return renamed;
}

FileCompletion::FileCompletion(ArticleWriter& writer)
	: m_openFiles(writer.m_openFiles), m_fileInfo(writer.m_fileInfo), m_target(writer.m_target),
	  m_outputFilename(writer.m_outputFilename), m_format(writer.m_format)
{
}

CompletionJob FileCompletion::Snapshot()
{
	// The file's own output name may be empty when this writer never prepared an article: take the name the file has.
	if (m_outputFilename.empty())
	{
		Guard guard = m_fileInfo->GuardOutputFile();
		m_outputFilename = m_fileInfo->GetOutputFilename();
	}

	CompletionJob job;
	bool outputInitialized = false;
	job.target = m_target;
	job.format = m_format;
	job.outputFilename = m_outputFilename;
	{
		GuardedDownloadQueue guard = DownloadQueue::Guard();
		job.fileId = m_fileInfo->GetId();
		job.infoName = std::string(m_fileInfo->GetNzbInfo()->GetName()) + PATH_SEPARATOR + m_fileInfo->GetFilename();
		job.filename = m_fileInfo->GetFilename();
		job.nzbDestDir = m_fileInfo->GetNzbInfo()->GetDestDir();
		job.successArticles = m_fileInfo->GetSuccessArticles();
		job.articleCount = static_cast<int>(m_fileInfo->GetArticles()->size());
		job.cached = m_fileInfo->GetCachedArticles() > 0;
		outputInitialized = m_fileInfo->GetOutputInitialized();
		job.hardLinked = m_fileInfo->IsHardLinked();
	}
	job.directWrite = (g_Options->GetDirectWrite() || m_target.forceDirectWrite) && outputInitialized;

	// The segments move under the cache flush mutex, so a flush cannot write them meanwhile. Taken after the queue guard
	// is released, so the queue lock is never held while the flush mutex is taken here.
	std::optional<ArticleCache::FlushGuard> flushGuard;
	if (job.cached)
	{
		flushGuard.emplace(g_ArticleCache->GuardFlush());
	}
	job.articles.reserve(m_fileInfo->GetArticles()->size());
	for (ArticleInfo* pa : m_fileInfo->GetArticles())
	{
		CompletionJob::Article article;
		article.status = pa->GetStatus();
		article.partNumber = pa->GetPartNumber();
		article.segmentOffset = pa->GetSegmentOffset();
		article.segmentSize = pa->GetSegmentSize();
		article.crc = pa->GetCrc();
		article.resultFilename = pa->GetResultFilename() ? pa->GetResultFilename() : "";
		if (article.status == ArticleInfo::aiFinished)
		{
			article.segment = pa->TakeSegment();
		}
		job.articles.push_back(std::move(article));
	}
	if (job.cached)
	{
		// All cached segments now belong to the job. Clearing the count keeps the cache thread from selecting this
		// completing file and flushing nothing in a loop while the lane works.
		m_fileInfo->SetCachedArticles(0);
	}
	return job;
}

void FileCompletion::ApplyResult(const CompletionResult& result)
{
	{
		GuardedDownloadQueue guard = DownloadQueue::Guard();
		NzbInfo* nzbInfo = m_fileInfo->GetNzbInfo();
		for (const CompletionResult::Line& line : result.messages)
		{
			nzbInfo->PrintMessage(line.kind, "%s", line.text.c_str());
		}
		if (result.diskFailed)
		{
			return;
		}
		if (result.failedArticles > 0)
		{
			m_fileInfo->SetFailedArticles(m_fileInfo->GetFailedArticles() + result.failedArticles);
			m_fileInfo->SetSuccessArticles(m_fileInfo->GetSuccessArticles() - result.failedArticles);
		}
		if (result.failAll)
		{
			FailAllArticles(m_fileInfo);
		}
		if (result.clearOutputName)
		{
			m_fileInfo->SetOutputFilename(nullptr);
		}

		ReportCompletionStatus(result.infoName);

		if (result.skipWrite)
		{
			m_fileInfo->SetCrc(0); // CRC not computed in SkipWrite mode
			m_fileInfo->SetOutputFilename("");
		}
		m_fileInfo->SetPartialChanged(false);
	}
	if (result.committed)
	{
		HandlePostProcessing(result.crc, result.finalOutputPath, result.filename, result.nzbDestDir);
	}
}

void FileCompletion::Run()
{
	CompletionJob job = Snapshot();
	ApplyResult(job.RunDisk(m_openFiles));
}

void FileCompletion::ReportCompletionStatus(std::string_view infoFilename)
{
	if (m_fileInfo->GetTotalArticles() == m_fileInfo->GetSuccessArticles())
	{
		m_fileInfo->GetNzbInfo()->PrintMessage(Message::mkInfo, "Successfully downloaded %s", infoFilename.data());
	}
	else if (m_fileInfo->GetMissedArticles() + m_fileInfo->GetFailedArticles() > 0)
	{
		m_fileInfo->GetNzbInfo()->PrintMessage(Message::mkWarning, "%i of %i article downloads failed for \"%s\"",
			m_fileInfo->GetMissedArticles() + m_fileInfo->GetFailedArticles(), m_fileInfo->GetTotalArticles(), infoFilename.data());
	}
	else
	{
		m_fileInfo->GetNzbInfo()->PrintMessage(Message::mkInfo, "Partially downloaded %s", infoFilename.data());
	}
}

void FileCompletion::HandlePostProcessing(uint32 crc,
								std::string_view currentPath,
								std::string_view originalFilename,
								std::string_view nzbDestDir)
{
	GuardedDownloadQueue guard = DownloadQueue::Guard();
	m_fileInfo->SetCrc(crc);
	m_fileInfo->SetOutputFilename(currentPath.data());

	// 1. Move to the NZB's current destination if the file or the NZB was renamed during completion. The file is
	// not in CompletedFiles yet, so step 3 does not move it.
	if (m_fileInfo->GetFilename() != originalFilename ||
		std::string_view(m_fileInfo->GetNzbInfo()->GetDestDir()) != nzbDestDir)
	{
		MoveOutputToDestDir(m_fileInfo);
	}

	// 2. Handle Hardlinks
	// The original is removed only when its hardlink exists: otherwise the data would be lost.
	if (m_fileInfo->IsHardLinked() && Util::EmptyStr(g_Options->GetInterDir()) &&
		FileSystem::FileExists(m_fileInfo->GetHardLinkPath().c_str()))
	{
		if (FileSystem::DeleteFile(m_fileInfo->GetOutputFilename().c_str()))
		{
			m_fileInfo->SetOutputFilename(nullptr);
			return;
		}
		else
		{
			m_fileInfo->GetNzbInfo()->PrintMessage(Message::mkError, "Cannot remove hardlink");
		}
	}

	// 3. Move Completed Files (if destination changed)
	if (m_fileInfo->GetNzbInfo()->GetDestDir() != nzbDestDir)
	{
		MoveCompletedFiles(m_fileInfo->GetNzbInfo(), nzbDestDir.data());
	}
}

bool FileCompletion::MoveOutputToDestDir(FileInfo* fileInfo)
{
	NzbInfo* nzbInfo = fileInfo->GetNzbInfo();
	if (Util::EmptyStr(nzbInfo->GetDestDir()))
	{
		return false;
	}

	CString newOfn = FileSystem::MakeUniqueFilename(nzbInfo->GetDestDir(), fileInfo->GetFilename());
	if (newOfn.Empty())
	{
		nzbInfo->PrintMessage(Message::mkError, "Could not rename file %s: unsafe file name %s",
			fileInfo->GetOutputFilename().c_str(), fileInfo->GetFilename());
		return false;
	}
	CString errmsg;
	if (!FileSystem::ForceDirectories(FileSystem::SplitPathAndFilename(newOfn.Str()).first.c_str(), errmsg))
	{
		nzbInfo->PrintMessage(Message::mkError, "Could not create directory for %s: %s", *newOfn, *errmsg);
		return false;
	}
	const std::string oldOfn = fileInfo->GetOutputFilename();
	if (!FileSystem::MoveFile(oldOfn.c_str(), *newOfn))
	{
		nzbInfo->PrintMessage(Message::mkError, "Could not rename file %s to %s: %s",
			oldOfn.c_str(), *newOfn, *FileSystem::GetLastErrorMessage());
		return false;
	}
	fileInfo->SetOutputFilename(newOfn);

	// The directory of the old name stays behind empty once its last file has left.
	const std::string oldDir = FileSystem::SplitPathAndFilename(oldOfn).first;
	if (FileSystem::DirEmpty(oldDir.c_str()))
	{
		FileSystem::RemoveDirectory(oldDir.c_str());
	}
	return true;
}

bool FileCompletion::MoveCompletedFiles(NzbInfo* nzbInfo, const char* oldDestDir)
{
	if (nzbInfo->GetSkipDiskWrite())
	{
		return true; // nothing was written, nothing to move
	}

	if (nzbInfo->GetCompletedFiles()->empty())
	{
		return true;
	}

	const fs::path destDir = fs::u8path(nzbInfo->GetDestDir());
	const fs::path oldDir  = fs::u8path(oldDestDir);
	boost::system::error_code ec;
	fs::create_directories(destDir, ec);
	if (ec)
	{
		nzbInfo->PrintMessage(
			Message::mkError,
			"Could not create directory %s: %s",
			nzbInfo->GetDestDir(),
			ec.message().c_str()
		);
		return false;
	}

	// move already downloaded files to new destination
	for (CompletedFile& completedFile : nzbInfo->GetCompletedFiles())
	{
		if (!FileSystem::IsSafeRelativePath(completedFile.GetFilename()))
		{
			nzbInfo->PrintMessage(Message::mkError, "Could not move file %s: unsafe path", completedFile.GetFilename());
			continue;
		}

		const auto fileName = fs::u8path(completedFile.GetFilename());
		const auto oldPath = oldDir / fileName;
		fs::path newPath = destDir / fileName;

		if (oldPath == newPath) continue;
		if (!fs::exists(oldPath, ec))
		{
			if (!fs::exists(newPath, ec))
			{
				nzbInfo->PrintMessage(Message::mkWarning, "Completed file %s is missing in %s", completedFile.GetFilename(), oldDestDir);
			}
			continue;
		}

		if (fs::exists(newPath, ec))
		{
			newPath = fs::make_unique_filename(newPath);
		}

		if (newPath.has_parent_path())
		{
			fs::create_directories(newPath.parent_path(), ec);
		}

		fs::move_file(oldPath, newPath, ec);
		if (ec)
		{
			const auto newPathStr = fs::u8string(newPath);
			nzbInfo->PrintMessage(Message::mkError, "Could not move file %s to %s: %s",
				oldPath.string().c_str(), newPathStr.c_str(), ec.message().c_str());
		}
		else
		{
			fs::path oldDirParent = oldDir.parent_path();
			fs::path parent = oldPath.parent_path();
			while (parent != oldDirParent)
			{
				if (fs::exists(parent, ec) && fs::is_empty(parent, ec))
				{
					fs::remove(parent, ec);
					parent = parent.parent_path();
				}
				else
				{
					break;
				}
			}
		}
	}

	if (fs::exists(oldDir, ec) && fs::is_empty(oldDir, ec))
	{
		bool pendingWrites = false;
		for (FileInfo* fileInfo : nzbInfo->GetFileList())
		{
			if (pendingWrites) break;

			if (fileInfo->GetOutputInitialized() && !fileInfo->GetOutputFilename().empty())
			{
				if (fileInfo->GetActiveDownloads() > 0)
				{
					Guard guard = fileInfo->GuardOutputFile();
					if (fileInfo->GetOutputInitialized()) pendingWrites = true;
				}
				else
				{
					pendingWrites = true;
				}
			}
		}

		if (!pendingWrites)
		{
			fs::remove(oldDir, ec);
		}
	}

	return true;
}
