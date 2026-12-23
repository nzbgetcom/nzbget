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

#include "ArticleWriter.h"
#include "DiskState.h"
#include "FileSystem.h"
#include "Log.h"
#include "OpenFiles.h"
#include "Options.h"
#include "Util.h"
#include "WorkState.h"

ArticleTargetSnapshot ArticleTargetSnapshot::Take(FileInfo* fileInfo)
{
	NzbInfo* nzbInfo = fileInfo->GetNzbInfo();
	ArticleTargetSnapshot target;
	target.destDir = nzbInfo->GetDestDir();
	target.fileId = fileInfo->GetId();
	target.dupeMode = nzbInfo->GetDupeMode();
	target.manyDupeFiles = nzbInfo->GetManyDupeFiles();
	target.forceDirectWrite = fileInfo->GetForceDirectWrite();
	target.skipDiskWrite = nzbInfo->GetSkipDiskWrite();
	target.removedWithoutRetry = fileInfo->GetDeleted() && !nzbInfo->KeepsFilesForRetry();
	return target;
}

void ArticleWriter::SetWriteBuffer(DiskFile& outFile, int recSize)
{
	if (g_Options->GetWriteBuffer() > 0)
	{
		outFile.SetWriteBuffer(recSize > 0 && recSize < g_Options->GetWriteBuffer() * 1024 ?
			recSize : g_Options->GetWriteBuffer() * 1024);
	}
}

void ArticleWriter::PauseDownloadOnDiskError()
{
	if (!g_WorkState->GetPauseDownload())
	{
		warn("Could not write to disk. Pausing download");
		g_WorkState->SetPauseDownload(true);
	}
}

void ArticleWriter::Prepare()
{
	BuildOutputFilename();
	m_resultFilename = m_articleInfo->GetResultFilename()
		? m_articleInfo->GetResultFilename()
		: "";
}

bool ArticleWriter::Start(network::nntp::ArticleFormat format, const char* filename, int64 fileSize,
						  int64 articleOffset, int articleSize)
{
	m_outFile.Close();
	m_format = format;
	m_articleOffset = articleOffset;
	m_articleSize = articleSize ? articleSize : m_articleInfo->GetSize();
	m_articlePtr = 0;

	// prepare file for writing
	if (m_format == network::nntp::ArticleFormat::Yenc)
	{
		if (g_Options->GetDupeCheck() && m_target.dupeMode != dmForce && !m_target.manyDupeFiles)
		{
			bool outputInitialized;
			{
				Guard guard = m_fileInfo->GuardOutputFile();
				outputInitialized = m_fileInfo->GetOutputInitialized();
				if (!g_Options->GetDirectWrite())
				{
					m_fileInfo->SetOutputInitialized(true);
				}
			}

			if (!outputInitialized && filename &&
				FileSystem::FileExists(BString<1024>("%s%c%s", m_target.destDir.c_str(), PATH_SEPARATOR, filename)))
			{
				detail("Article %s is a duplicate of an existing file", filename);
				m_duplicate = true;
				return false;
			}
		}

		if (g_Options->GetDirectWrite())
		{
			Guard guard = m_fileInfo->GuardOutputFile();
			if (!m_fileInfo->GetOutputInitialized())
			{
				if (!GetSkipDiskWrite() && !CreateOutputFile(fileSize))
				{
					return false;
				}
				m_fileInfo->SetOutputInitialized(true);
			}
		}
	}

	// allocate cache buffer
	if (g_Options->GetArticleCache() > 0 && !g_Options->GetRawArticle() &&
		(!g_Options->GetDirectWrite() || m_format == network::nntp::ArticleFormat::Yenc))
	{
		m_articleData = g_ArticleCache->Alloc(m_articleSize);

		while (!m_articleData.GetData() && g_ArticleCache->GetFlushing())
		{
			g_ArticleCache->WaitWhileFlushing();
			m_articleData = g_ArticleCache->Alloc(m_articleSize);
		}

		if (!m_articleData.GetData())
		{
			// Reported once per process: it is the hint to raise ArticleCache, and per article it would lock the log
			// for each one.
			static std::atomic<bool> reported{false};
			if (!reported.exchange(true))
			{
				detail("Article cache is full, using disk for %s", m_infoName.c_str());
			}
			debug("Article cache is full, using disk for %s", m_infoName.c_str());
		}
	}

	if (!m_articleData.GetData())
	{
		if (GetSkipDiskWrite())
		{
			return true;
		}

		bool directWrite = (g_Options->GetDirectWrite() || m_target.forceDirectWrite) &&
						   m_format == network::nntp::ArticleFormat::Yenc;
		const char* outFilename = directWrite ? m_outputFilename.c_str() : m_tempFilename.c_str();
		if (directWrite)
		{
			std::string errmsg;
			m_positional = m_openFiles.Acquire(m_fileInfo->GetId(), outFilename, errmsg);
			if (!m_positional)
			{
				m_fileInfo->GetNzbInfo()->PrintMessage(Message::mkError, "Could not open file %s: %s", outFilename,
													   errmsg.c_str());
				return false;
			}
			m_outOffset = m_articleOffset;
			return true;
		}
		if (!m_outFile.Open(outFilename, DiskFile::omWrite))
		{
			m_fileInfo->GetNzbInfo()->PrintMessage(Message::mkError, "Could not create file %s: %s", outFilename,
												   *FileSystem::GetLastErrorMessage());
			return false;
		}
		SetWriteBuffer(m_outFile, m_articleInfo->GetSize());
	}

	return true;
}

bool ArticleWriter::GetSkipDiskWrite() { return m_target.skipDiskWrite || g_Options->GetSkipWrite(); }

bool ArticleWriter::Write(const char* buffer, int len)
{
	if (!g_Options->GetRawArticle())
	{
		m_articlePtr += len;
	}

	if (m_articlePtr > m_articleSize)
	{
		// An attempt to write beyond article border is detected.
		// That's an error condition (damaged article).
		// We return 'false' since this isn't a fatal disk error and
		// article size mismatch will be detected in decoder check anyway.
		return true;
	}

	if (!g_Options->GetRawArticle() && m_articleData.GetData())
	{
		memcpy(m_articleData.GetData() + m_articlePtr - len, buffer, len);
		return true;
	}

	if (GetSkipDiskWrite())
	{
		return true;
	}

	if (m_positional)
	{
		if (!m_positional->WriteAt(m_outOffset, buffer, len))
		{
			m_fileInfo->GetNzbInfo()->PrintMessage(Message::mkError, "Could not write file %s: %s",
				m_outputFilename.c_str(), *FileSystem::GetLastErrorMessage());
			return false;
		}
		m_outOffset += len;
		return true;
	}

	if (m_outFile.Write(buffer, len) == len)
	{
		return true;
	}
	m_fileInfo->GetNzbInfo()->PrintMessage(Message::mkError, "Could not write file %s: %s",
		m_tempFilename.c_str(), *FileSystem::GetLastErrorMessage());
	return false;
}

bool ArticleWriter::Finish(bool success)
{
	// A close that fails means buffered bytes never reached the temporary file, so the article cannot succeed.
	const bool closed = !m_outFile.Active() || m_outFile.Close();
	m_positional.reset();

	if (!success || !closed)
	{
		if (success)
		{
			m_fileInfo->GetNzbInfo()->PrintMessage(Message::mkError, "Could not write file %s: %s",
				m_tempFilename.c_str(), *FileSystem::GetLastErrorMessage());
		}
		if (!GetSkipDiskWrite())
		{
			FileSystem::DeleteFile(m_tempFilename.c_str());
			FileSystem::DeleteFile(m_resultFilename.c_str());
		}
		return false;
	}

	bool directWrite =
		(g_Options->GetDirectWrite() || m_target.forceDirectWrite) && m_format == network::nntp::ArticleFormat::Yenc;

	if (!g_Options->GetRawArticle())
	{
		if (!directWrite && !m_articleData.GetData())
		{
			if (!GetSkipDiskWrite())
			{
				if (!FileSystem::MoveFile(m_tempFilename.c_str(), m_resultFilename.c_str()))
				{
					m_fileInfo->GetNzbInfo()->PrintMessage(Message::mkError,
						"Could not rename file %s to %s: %s", m_tempFilename.c_str(), m_resultFilename.c_str(),
						*FileSystem::GetLastErrorMessage());
					FileSystem::DeleteFile(m_tempFilename.c_str());
					return false;
				}
			}
		}

		if (m_articleData.GetData())
		{
			if (m_articleSize != m_articlePtr)
			{
				g_ArticleCache->Realloc(&m_articleData, m_articlePtr);
			}
			Guard contentGuard = g_ArticleCache->GuardContent();
			m_articleInfo->AttachSegment(std::make_unique<CachedSegmentData>(std::move(m_articleData)), m_articleOffset, m_articlePtr);
			m_fileInfo->SetCachedArticles(m_fileInfo->GetCachedArticles() + 1);
		}
		else
		{
			m_articleInfo->SetSegmentOffset(m_articleOffset);
			m_articleInfo->SetSegmentSize(m_articlePtr);
		}
	}
	else
	{
		// rawmode
		if (!GetSkipDiskWrite())
		{
			if (!FileSystem::MoveFile(m_tempFilename.c_str(), m_resultFilename.c_str()))
			{
				m_fileInfo->GetNzbInfo()->PrintMessage(Message::mkError,
					"Could not move file %s to %s: %s", m_tempFilename.c_str(), m_resultFilename.c_str(),
					*FileSystem::GetLastErrorMessage());
				FileSystem::DeleteFile(m_tempFilename.c_str());
				return false;
			}
		}
	}
	return true;
}

/* creates output file and subdirectores */
bool ArticleWriter::CreateOutputFile(int64 size)
{
	m_openFiles.Close(m_fileInfo->GetId());
	if (FileSystem::FileExists(m_outputFilename.c_str()))
	{
		if (FileSystem::FileSize(m_outputFilename.c_str()) == size)
		{
			// keep existing old file from previous program session
			return true;
		}
		// delete existing old file from previous program session
		FileSystem::DeleteFile(m_outputFilename.c_str());
	}

	// ensure the directory exist
	BString<1024> destDir;
	destDir.Set(m_outputFilename.c_str(), (int)(FileSystem::BaseFileName(m_outputFilename.c_str()) - m_outputFilename.c_str()));
	CString errmsg;

	if (!FileSystem::ForceDirectories(destDir, errmsg))
	{
		m_fileInfo->GetNzbInfo()->PrintMessage(Message::mkError,
			"Could not create directory %s: %s", *destDir, *errmsg);
		return false;
	}

	if (!FileSystem::AllocateFile(m_outputFilename.c_str(), size, g_Options->GetArticleCache() == 0, errmsg))
	{
		m_fileInfo->GetNzbInfo()->PrintMessage(Message::mkError,
			"Could not create file %s: %s", m_outputFilename.c_str(), *errmsg);
		return false;
	}

	return true;
}

void ArticleWriter::BuildOutputFilename()
{
	if (!m_fileInfo || !m_articleInfo)
		return;

	const char* tmpDir = g_Options->GetTempDir();
	const char* destDir = m_target.destDir.c_str();
	if (Util::EmptyStr(tmpDir) || Util::EmptyStr(destDir))
		return;

	// Per article: plain concatenation, no stream state; the part number keeps its three-digit form.
	char part[16];
	snprintf(part, sizeof(part), "%03i", m_articleInfo->GetPartNumber());
	std::string filename = std::string(tmpDir) + PATH_SEPARATOR + std::to_string(m_target.fileId) + "." + part;

	m_articleInfo->SetResultFilename(filename.c_str());
	m_tempFilename = filename + ".tmp";

	if (g_Options->GetDirectWrite() || m_target.forceDirectWrite)
	{
		Guard guard = m_fileInfo->GuardOutputFile();
		const std::string& outputFilename = m_fileInfo->GetOutputFilename();

		if (!outputFilename.empty())
		{
			filename = outputFilename;
		}
		else
		{
			filename = std::string(destDir) + PATH_SEPARATOR + std::to_string(m_target.fileId) + ".out.tmp";
			m_fileInfo->SetOutputFilename(filename);
		}

		m_outputFilename = std::move(filename);
	}
 }

bool ArticleWriter::FlushCache()
{
	detail("Flushing cache for %s", m_infoName.c_str());

	bool directWrite = g_Options->GetDirectWrite() && m_fileInfo->GetOutputInitialized();
	DiskFile outfile;
	bool needBufFile = false;
	int flushedArticles = 0;
	int64 flushedSize = 0;
	bool diskFailed = false;
	const bool discard = GetSkipDiskWrite() || m_target.removedWithoutRetry;

	{
		ArticleCache::FlushGuard flushGuard = g_ArticleCache->GuardFlush();

		std::vector<ArticleInfo*> cachedArticles;

		{
			Guard contentGuard = g_ArticleCache->GuardContent();

			if (m_fileInfo->GetFlushLocked())
			{
				return true;
			}

			m_fileInfo->SetFlushLocked(true);

			cachedArticles.reserve(m_fileInfo->GetArticles()->size());
			for (ArticleInfo* pa : m_fileInfo->GetArticles())
			{
				if (pa->GetSegmentContent())
				{
					cachedArticles.push_back(pa);
				}
			}
		}

		for (ArticleInfo* pa : cachedArticles)
		{
			if (!discard)
			{
				if (directWrite && !outfile.Active())
				{
					const std::string& outputFilename = m_fileInfo->GetOutputFilename();
					if (!outfile.Open(outputFilename.c_str(), DiskFile::omReadWrite))
					{
						m_fileInfo->GetNzbInfo()->PrintMessage(Message::mkError,
							"Could not open file %s: %s", outputFilename.c_str(),
							*FileSystem::GetLastErrorMessage());
						diskFailed = true;
						break;
					}
					needBufFile = true;
				}

				BString<1024> destFile;

				if (!directWrite)
				{
					destFile.Format("%s.tmp", pa->GetResultFilename());
					if (!outfile.Open(destFile, DiskFile::omWrite))
					{
						m_fileInfo->GetNzbInfo()->PrintMessage(Message::mkError,
							"Could not create file %s: %s", *destFile,
							*FileSystem::GetLastErrorMessage());
						diskFailed = true;
						break;
					}
					needBufFile = true;
				}

				if (outfile.Active() && needBufFile)
				{
					SetWriteBuffer(outfile, 0);
					needBufFile = false;
				}

				if (directWrite)
				{
					outfile.Seek(pa->GetSegmentOffset());
				}

				// Flushed here, so a full disk shows before the segment is dropped.
				bool written = outfile.Write(pa->GetSegmentContent(), pa->GetSegmentSize()) == pa->GetSegmentSize() &&
					outfile.Flush();
				if (!written)
				{
					m_fileInfo->GetNzbInfo()->PrintMessage(Message::mkError, "Could not write cached article for %s: %s",
						m_infoName.c_str(), *FileSystem::GetLastErrorMessage());
				}

				if (!directWrite)
				{
					const bool closed = outfile.Close();
					if (!closed)
					{
						m_fileInfo->GetNzbInfo()->PrintMessage(Message::mkError, "Could not close file %s: %s",
							*destFile, *FileSystem::GetLastErrorMessage());
					}

					// A truncated temp file must not become the article's result.
					if (!written || !closed)
					{
						FileSystem::DeleteFile(*destFile);
						written = false;
					}
					else if (!FileSystem::MoveFile(destFile, pa->GetResultFilename()))
					{
						m_fileInfo->GetNzbInfo()->PrintMessage(Message::mkError,
							"Could not rename file %s to %s: %s", *destFile, pa->GetResultFilename(),
							*FileSystem::GetLastErrorMessage());
						written = false;
					}
				}

				// A segment the disk refused stays in the cache, to be written once there is room.
				if (!written)
				{
					diskFailed = true;
					break;
				}

				flushedSize += pa->GetSegmentSize();
				flushedArticles++;
				pa->DiscardSegment();
			}
			else
			{
				flushedSize += pa->GetSegmentSize();
				flushedArticles++;
				pa->DiscardSegment();
			}
		}

		outfile.Close();

		{
			Guard contentGuard = g_ArticleCache->GuardContent();
			m_fileInfo->SetCachedArticles(m_fileInfo->GetCachedArticles() - flushedArticles);
			m_fileInfo->SetFlushLocked(false);
		}
	}

	if (discard)
	{
		detail("Discarded %i articles (%.2f MB) from cache (SkipWrite or removed file) for %s", flushedArticles,
			   static_cast<double>(flushedSize / 1024.0 / 1024.0), m_infoName.c_str());
	}
	else
	{
		detail("Saved %i articles (%.2f MB) from cache into disk for %s", flushedArticles,
			static_cast<double>(flushedSize / 1024.0 / 1024.0), m_infoName.c_str());
	}

	if (diskFailed)
	{
		PauseDownloadOnDiskError();
	}
	return !diskFailed;
}
