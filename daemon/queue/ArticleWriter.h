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


#ifndef ARTICLEWRITER_H
#define ARTICLEWRITER_H

#include "DecodeTypes.h"
#include "ArticleCache.h"
#include "DownloadInfo.h"
#include "FileSystem.h"
#include "NString.h"
#include "OpenFiles.h"
#include "PositionalFile.h"
#include <atomic>
#include <functional>
#include <optional>
#include <string>

/// The queue fields a disk writer reads. The queue takes it under its lock when the article job is created,
/// so a disk lane never reads DownloadQueue objects while the queue changes them.
struct ArticleTargetSnapshot
{
	/// Must be called under DownloadQueue::Guard().
	static ArticleTargetSnapshot Take(FileInfo* fileInfo);

	std::string destDir;
	int fileId = 0;
	EDupeMode dupeMode = dmScore;
	bool manyDupeFiles = false;
	bool forceDirectWrite = false;
	bool skipDiskWrite = false;
	/// Deleted and not kept for retry: its cached articles are released without a write.
	bool removedWithoutRetry = false;
};

class ArticleWriter
{
public:
	explicit ArticleWriter(disk::OpenFiles& openFiles) : m_openFiles(openFiles) {}

	void SetInfoName(const char* infoName) { m_infoName = infoName ? infoName : ""; }
	void SetInfoName(std::string infoName) { m_infoName = std::move(infoName); }
	void SetFileInfo(FileInfo* fileInfo) { m_fileInfo = fileInfo; }
	void SetArticleInfo(ArticleInfo* articleInfo) { m_articleInfo = articleInfo; }
	void SetTarget(ArticleTargetSnapshot target) { m_target = std::move(target); }
	void Prepare();
	bool Start(network::nntp::ArticleFormat format, const char* filename, int64 fileSize, int64 articleOffset,
			   int articleSize);
	bool Write(const char* buffer, int len);
	/// Returns true only for a successful article that is in place: a failed close or rename is not a write.
	bool Finish(bool success);
	/// The CRC the file completion combines into the file's CRC; set before Finish of a successful article.
	void SetArticleCrc(uint32 crc)
	{
		if (m_articleInfo) m_articleInfo->SetCrc(crc);
	}
	bool GetDuplicate() { return m_duplicate; }
	/// False when the disk refused a write: the refused segments stay in the cache and downloading is paused.
	bool FlushCache();
	/// The disk refused a write (full, read-only, gone): downloading stops, so that nothing is lost or counted as failed.
	static void PauseDownloadOnDiskError();

private:
	// Reads the file state once when the file completes; the writer's per-article fields stay private.
	friend class FileCompletion;
	friend class CompletionJob;

	bool GetSkipDiskWrite();

	disk::OpenFiles& m_openFiles;
	FileInfo* m_fileInfo = nullptr;
	ArticleInfo* m_articleInfo = nullptr;
	ArticleTargetSnapshot m_target;
	DiskFile m_outFile;
	// DirectWrite output: the handle is shared with the open-file registry; this writer only releases it.
	std::shared_ptr<disk::PositionalFile> m_positional;
	int64 m_outOffset{0};
	std::string m_tempFilename;
	std::string m_outputFilename;
	std::string m_resultFilename;
	std::string m_infoName;
	CachedSegmentData m_articleData;
	int64 m_articleOffset{0};
	int m_articleSize{0};
	int m_articlePtr{0};
	network::nntp::ArticleFormat m_format = network::nntp::ArticleFormat::Unknown;
	bool m_duplicate = false;

	bool CreateOutputFile(int64 size);
	void BuildOutputFilename();
	static void SetWriteBuffer(DiskFile& outFile, int recSize);
};

#endif
