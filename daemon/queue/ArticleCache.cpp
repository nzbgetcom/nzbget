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

#include "ArticleCache.h"
#include "ArticleWriter.h"
#include "DiskState.h"
#include "Log.h"
#include "Options.h"

CachedSegmentData::~CachedSegmentData()
{
	if (g_ArticleCache)
	{
		g_ArticleCache->Free(this);
	}
}

CachedSegmentData& CachedSegmentData::operator=(CachedSegmentData&& other)
{
	if (g_ArticleCache)
	{
		g_ArticleCache->Free(this);
	}
	m_data = other.m_data;
	m_size = other.m_size;
	other.m_data = nullptr;
	other.m_size = 0;
	return *this;
}

CachedSegmentData ArticleCache::Alloc(int size)
{
	std::lock_guard<std::mutex> guard(m_allocMutex);

	void* p = nullptr;

	if (m_allocated + size <= (size_t)g_Options->GetArticleCache() * 1024 * 1024)
	{
		p = malloc(size);
		if (p)
		{
			if (!m_allocated && g_Options->GetServerMode() && g_Options->GetContinuePartial()
				&& !g_Options->GetSkipWrite())
			{
				g_DiskState->WriteCacheFlag();
			}
			m_allocated += size;
			// Wakes Run() for a threshold crossing; a notification sent with m_allocMutex held is safe.
			m_allocCond.notify_all();
		}
	}

	return CachedSegmentData((char*)p, p ? size : 0);
}

bool ArticleCache::Realloc(CachedSegmentData* segment, int newSize)
{
	std::lock_guard<std::mutex> guard(m_allocMutex);

	void* p = realloc(segment->m_data, newSize);
	if (p)
	{
		m_allocated += newSize - segment->m_size;
		segment->m_size = newSize;
		segment->m_data = (char*)p;
	}

	return p;
}

void ArticleCache::Free(CachedSegmentData* segment)
{
	if (segment->m_size)
	{
		free(segment->m_data);

		std::lock_guard<std::mutex> guard(m_allocMutex);
		m_allocated -= segment->m_size;
		if (!m_allocated && !m_keepFlag && g_Options->GetServerMode() && g_Options->GetContinuePartial())
		{
			g_DiskState->DeleteCacheFlag();
		}
	}
}

void ArticleCache::Run()
{
	// automatically flush the cache if it is filled to 90% (only in DirectWrite mode)
	size_t fillThreshold = (size_t)g_Options->GetArticleCache() * 1024 * 1024 / 100 * 90;

	int resetCounter = 0;
	bool justFlushed = false;
	while (!IsStopped() || m_allocated > 0)
	{
		if ((justFlushed || resetCounter >= 1000 || IsStopped() ||
			(g_Options->GetDirectWrite() && m_allocated >= fillThreshold)) &&
			m_allocated > 0)
		{
			justFlushed = CheckFlush(IsStopped() || m_allocated >= fillThreshold);
			resetCounter = 0;
			if (!justFlushed)
			{
				if (IsStopped() && m_flushFailed)
				{
					std::lock_guard<std::mutex> lk(m_allocMutex);
					m_keepFlag = true;
					break;
				}
				// The disk refused the flush, or nothing can be flushed yet: wait instead of spinning.
				std::unique_lock<std::mutex> lk(m_allocMutex);
				m_allocCond.wait_for(lk, std::chrono::seconds(1));
			}
		}
		else if (!m_allocated)
		{
			std::unique_lock<std::mutex> lk(m_allocMutex);
			m_allocCond.wait(lk, [&] { return IsStopped() || m_allocated > 0; });
			resetCounter = 0;
		}
		else
		{
			// Woken by a threshold crossing or Stop(); otherwise the 5 s flush interval has passed.
			std::unique_lock<std::mutex> lk(m_allocMutex);
			const bool triggered = m_allocCond.wait_for(
				lk, std::chrono::seconds(5),
				[&] { return IsStopped() || (g_Options->GetDirectWrite() && m_allocated >= fillThreshold); });
			resetCounter = triggered ? 0 : 1000;
		}
	}
}

void ArticleCache::Stop()
{
	Thread::Stop();

	// Resume Run() to exit it
	std::lock_guard<std::mutex> guard(m_allocMutex);
	m_allocCond.notify_all();
}

bool ArticleCache::CheckFlush(bool flushEverything)
{
	debug("Checking cache, Allocated: %i, FlushEverything: %i", (int)m_allocated, (int)flushEverything);

	BString<1024> infoName;
	ArticleTargetSnapshot target;

	{
		GuardedDownloadQueue downloadQueue = DownloadQueue::Guard();
		for (NzbInfo* nzbInfo : downloadQueue->GetQueue())
		{
			if (m_fileInfo)
			{
				break;
			}

			for (FileInfo* fileInfo : nzbInfo->GetFileList())
			{
				if (fileInfo->GetCachedArticles() > 0
					&& (fileInfo->GetActiveDownloads() == 0 || flushEverything)
					&& (!fileInfo->GetNzbInfo()->GetSkipDiskWrite() || flushEverything))
				{
					target = ArticleTargetSnapshot::Take(fileInfo);
					{
						std::lock_guard<std::mutex> guard(m_allocMutex);
						m_fileInfo = fileInfo;
					}
					infoName.Format("%s%c%s", m_fileInfo->GetNzbInfo()->GetName(), PATH_SEPARATOR, m_fileInfo->GetFilename());
					break;
				}
			}
		}
	}

	m_flushFailed = false;
	if (m_fileInfo)
	{
		ArticleWriter articleWriter(m_openFiles);
		articleWriter.SetFileInfo(m_fileInfo);
		articleWriter.SetTarget(std::move(target));
		articleWriter.SetInfoName(infoName);
		m_flushFailed = !articleWriter.FlushCache();
		{
			std::lock_guard<std::mutex> guard(m_allocMutex);
			m_fileInfo = nullptr;
		}
		m_allocCond.notify_all();
		return !m_flushFailed;
	}

	debug("Checking cache... nothing to flush");

	return false;
}

ArticleCache::FlushGuard::FlushGuard(Mutex& mutex) : m_guard(&mutex)
{
	std::lock_guard<std::mutex> guard(g_ArticleCache->m_allocMutex);
	g_ArticleCache->m_flushing = true;
}

ArticleCache::FlushGuard::~FlushGuard()
{
	if (m_guard)
	{
		{
			std::lock_guard<std::mutex> guard(g_ArticleCache->m_allocMutex);
			g_ArticleCache->m_flushing = false;
		}
		g_ArticleCache->m_allocCond.notify_all();
	}
}

void ArticleCache::WaitForFlushOf(FileInfo* fileInfo)
{
	std::unique_lock<std::mutex> lock(m_allocMutex);
	m_allocCond.wait(lock, [&] { return m_fileInfo != fileInfo; });
}

void ArticleCache::WaitWhileFlushing()
{
	std::unique_lock<std::mutex> lock(m_allocMutex);
	m_allocCond.wait(lock, [this] { return !m_flushing; });
}
