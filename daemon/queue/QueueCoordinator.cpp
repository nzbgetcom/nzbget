/*
 *  This file is part of nzbget. See <https://nzbget.com>.
 *
 *  Copyright (C) 2005 Bo Cordes Petersen <placebodk@users.sourceforge.net>
 *  Copyright (C) 2007-2019 Andrey Prygunkov <hugbug@users.sourceforge.net>
 *  Copyright (C) 2025-2026 Denis <denis@nzbget.com>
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
 *  along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "nzbget.h"

#include "QueueCoordinator.h"
#include "ArticleWriteSink.h"
#include "ArticleWriter.h"
#include "FileCompletion.h"
#include "Deobfuscation.h"
#include "DiskState.h"
#include "FileSystem.h"
#include "Options.h"
#include "ParParser.h"
#include "Reply.h"
#include "ServerPool.h"
#include "StatMeter.h"
#include "Util.h"
#include "WorkState.h"
#include "nzbget.h"

#include <exception>

#include <optional>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>

namespace
{

template <typename Fn>
struct ScopeExit
{
	Fn fn;
	~ScopeExit() noexcept
	{
		try
		{
			fn();
		}
		catch (...)
		{
		}
	}
};

template <typename Fn>
ScopeExit(Fn) -> ScopeExit<Fn>;

CompletionResult FailureCompletion(FileInfo* fileInfo, const std::string& reason)
{
	CompletionResult result;
	result.failAll = true;
	const char* filename = fileInfo->GetFilename() ? fileInfo->GetFilename() : "";
	result.infoName = std::string(fileInfo->GetNzbInfo()->GetName()) + PATH_SEPARATOR + filename;
	result.filename = filename;
	result.nzbDestDir = fileInfo->GetNzbInfo()->GetDestDir();
	result.messages.push_back({"Could not complete " + result.infoName + ": " + reason, Message::mkError});
	return result;
}

// Forced downloads and ExtraPriority files keep going under a temporary pause; everything else waits for it.
bool RunsDuringTempPause(FileInfo* fileInfo)
{
	return fileInfo->GetExtraPriority() || fileInfo->GetNzbInfo()->GetForcePriority();
}

} // namespace

bool QueueCoordinator::CoordinatorDownloadQueue::EditEntry(
	int ID, EEditAction action, const char* args)
{
	return m_owner->m_queueEditor.EditEntry(&m_owner->m_downloadQueue, ID, action, args);
}

bool QueueCoordinator::CoordinatorDownloadQueue::EditList(
	IdList* idList, NameList* nameList, EMatchMode matchMode, EEditAction action, const char* args)
{
	m_massEdit = true;
	bool ret = m_owner->m_queueEditor.EditList(&m_owner->m_downloadQueue, idList, nameList, matchMode, action, args);
	m_massEdit = false;
	if (m_wantSave)
	{
		Save();
	}
	return ret;
}

void QueueCoordinator::CoordinatorDownloadQueue::Save()
{
	if (m_massEdit)
	{
		m_wantSave = true;
		return;
	}

	if (g_Options->GetServerMode())
	{
		// the full save discards "progress" at its end; a progress commit still renaming would bring it back.
		// Waiting here would block the queue guard while the commit continuation needs the executor to end. Mark the
		// save pending instead; the continuation runs it after the commit ends, and the changed flags stay set until then.
		if (!m_owner->m_progressGate.BeginSave())
		{
			m_owner->WakeUp();
			return;
		}
		g_DiskState->SaveDownloadQueue(this, m_historyChanged);
		m_stateChanged = true;
	}

	for (NzbInfo* nzbInfo : GetQueue())
	{
		nzbInfo->SetChanged(false);
	}

	m_wantSave = false;
	m_historyChanged = false;

	// queue has changed, time to wake up if in standby
	m_owner->WakeUp();
}

void QueueCoordinator::CoordinatorDownloadQueue::SaveChanged()
{
	if (g_Options->GetServerMode())
	{
		m_owner->CommitProgress(this);
		m_stateChanged = true;
	}
}

QueueCoordinator::QueueCoordinator(async::Executor control, network::nntp::ArticleService& articles,
								   async::WorkerService& worker, disk::OpenFiles& openFiles)
	: m_directRenamer(this, openFiles), m_nntp(articles), m_worker(worker), m_openFiles(openFiles),
	  m_executor(control), m_tick(m_executor)
{
	debug("Creating QueueCoordinator");

	CoordinatorDownloadQueue::Init(&m_downloadQueue);
	g_WorkState->Attach(this);
	m_nntp.SetProgressListener([this] { WakeUp(); });
}

void QueueCoordinator::Start()
{
	Load();
	ApplyWorkState();
	g_StatMeter->IntervalCheck();
	WakeUp();
}

QueueCoordinator::~QueueCoordinator()
{
	debug("Destroying QueueCoordinator");

	// Without Stop() the downloads are not waited for; the pump must still stop touching this object.
	if (!m_stopping.exchange(true))
	{
		CloseExecutor();
	}
	g_WorkState->Detach(this);
	CoordinatorDownloadQueue::Final();

	debug("QueueCoordinator destroyed");
}

void QueueCoordinator::Load()
{
	GuardedDownloadQueue downloadQueue = DownloadQueue::Guard();

	bool statLoaded = true;
	bool perfectServerMatch = true;
	bool queueLoaded = false;

	if (g_Options->GetServerMode())
	{
		statLoaded = g_StatMeter->Load(&perfectServerMatch);

		if (g_DiskState->DownloadQueueExists())
		{
			queueLoaded = g_DiskState->LoadDownloadQueue(downloadQueue, g_ServerPool->GetServers());
		}
		else
		{
			g_DiskState->DiscardDownloadQueue();
		}
	}

	PublishAdmission(downloadQueue);
	if (queueLoaded && statLoaded)
	{
		g_DiskState->CleanupTempDir(downloadQueue);
	}

	if (queueLoaded && statLoaded && !perfectServerMatch)
	{
		debug("Changes in section <NEWS SERVERS> of config file detected, resaving queue");

		// re-save current server list into diskstate to update server ids
		g_StatMeter->Save();

		// re-save queue into diskstate to update server ids
		downloadQueue->HistoryChanged();
		downloadQueue->Save();

		// re-save file states into diskstate to update server ids
		if (g_Options->GetServerMode())
		{
			for (NzbInfo* nzbInfo : downloadQueue->GetQueue())
			{
				if (g_Options->GetContinuePartial())
				{
					for (FileInfo* fileInfo : nzbInfo->GetFileList())
					{
						if (!fileInfo->GetArticles()->empty())
						{
							g_DiskState->SaveFileState(fileInfo, false);
						}
					}
				}

				for (CompletedFile& completedFile : nzbInfo->GetCompletedFiles())
				{
					if ((completedFile.GetStatus() == CompletedFile::cfPartial ||
						 completedFile.GetStatus() == CompletedFile::cfFailure) &&
						completedFile.GetId() > 0)
					{
						FileInfo fileInfo(completedFile.GetId());
						if (g_DiskState->LoadFileState(&fileInfo, g_ServerPool->GetServers(), true))
						{
							g_DiskState->SaveFileState(&fileInfo, true);
						}
					}
				}
			}
		}
	}

	CoordinatorDownloadQueue::Loaded();
}

// A pump starts at most this many articles, then posts itself again: results queued meanwhile are drained at the next
// run, so a large queue cannot keep the executor busy.
constexpr int MAX_ARTICLE_STARTS_PER_PUMP = 16;

// Runs on m_executor. Starts up to MAX_ARTICLE_STARTS_PER_PUMP articles, collects the results and does the once-per-second
// housekeeping.
void QueueCoordinator::Pump()
{
	// cleared before the drain: a result pushed after the drain finds it clear and queues the next pump
	m_pumpPending.store(false, std::memory_order_release);
	ProcessCompletions();

	bool standBy = true;
	bool started = false;
	// Each start takes the queue guard again and re-checks the capacity, the pauses and the work state, so the batch
	// stops where a one-start pump would have stopped.
	for (int starts = 0; starts < MAX_ARTICLE_STARTS_PER_PUMP; ++starts)
	{
		GuardedDownloadQueue downloadQueue = DownloadQueue::Guard();
		// A pause or quota change may hide the leader's order from the queue: the queued jobs it no longer serves go back.
		if (m_workStateChanged.exchange(false, std::memory_order_acq_rel))
		{
			WithdrawWaitingArticles(downloadQueue);
		}

		FileInfo* fileInfo = nullptr;
		ArticleInfo* articleInfo = nullptr;
		int articleIndex = -1;
		// with no usable server nothing is started: the articles would only wait, and the queue would never stand by
		bool canProceed = !m_stopping && m_nntp.HasUsableServer() && m_nntp.Capacity() > 0;
		// without a free slot the scan is skipped; m_hasMoreJobs stays set through m_outstanding, and the next scan
		// runs when a result or the tick wakes the pump
		bool hasMoreArticles = (canProceed || m_outstanding.empty()) &&
			GetNextArticle(downloadQueue, fileInfo, articleInfo, articleIndex);

		started = false;
		if (hasMoreArticles && canProceed && (!g_WorkState->GetTempPauseDownload() || RunsDuringTempPause(fileInfo)))
		{
			started = StartArticleDownload(fileInfo, articleInfo, articleIndex);
		}

		m_hasMoreJobs = hasMoreArticles || !m_outstanding.empty() || m_pendingCompletions > 0;
		standBy = m_outstanding.empty() && m_pendingCompletions == 0;
		if (m_stopping && standBy)
		{
			NotifyDrained();
		}
		if (!started)
		{
			break;
		}
	}

	if (standBy != m_wasStandBy)
	{
		g_StatMeter->EnterLeaveStandBy(standBy);
		g_WorkState->SetDownloading(!standBy);
		m_wasStandBy = standBy;
		if (standBy)
		{
			SaveAllPartialState();
		}
	}

	if (started)
	{
		// the next batch runs in its own handler, after the results that are already queued
		WakeUp();
	}
	else if (!standBy)
	{
		g_StatMeter->AddSpeedReading(0);
	}

	// this code should not be called too often, once per second is OK
	const time_t now = Util::CurrentTime();
	if (m_lastReset != now)
	{
		if (!standBy)
		{
			SaveAllPartialState();
		}
		g_StatMeter->IntervalCheck();
		g_Log->IntervalCheck();
		Util::SetStandByMode(standBy);
		m_lastReset = now;
	}

	ArmTick();
}

// Re-armed on every pump: the timer is the housekeeping clock, the results and WorkState changes wake the pump.
void QueueCoordinator::ArmTick()
{
	auto ticket = m_work.Enter();
	if (m_tickDisarmed || !ticket)
	{
		return;
	}
	m_tick.expires_after(std::chrono::seconds(1));
	m_tick.async_wait(
		[this, ticket = std::move(*ticket)](const boost::system::error_code& ec)
		{
			if (!ec)
			{
				Pump();
			}
		});
}

void QueueCoordinator::WakeUp()
{
	debug("Waking up QueueCoordinator");
	// one queued pump drains every result pushed before it runs; a second post would only find nothing
	if (!m_pumpPending.exchange(true, std::memory_order_acq_rel))
	{
		async::PostCounted(m_work, m_executor, [this] { Pump(); });
	}
}

// No handler of the executor runs after this: the tick is disarmed, the gate waits for the handlers already queued,
// and the progress listener is removed so the component no longer calls into this object.
void QueueCoordinator::CloseExecutor()
{
	boost::asio::dispatch(m_executor, boost::asio::use_future(
										[this]
										{
											m_tickDisarmed = true;
											m_tick.cancel();
										}))
		.get();
	m_work.CloseAndWait();
	m_nntp.SetProgressListener({});
}

void QueueCoordinator::NotifyDrained()
{
	std::lock_guard<std::mutex> lock(m_drainMutex);
	m_drained = true;
	m_drainCond.notify_all();
}

void QueueCoordinator::WaitDrained()
{
	std::unique_lock<std::mutex> lock(m_drainMutex);
	m_drainCond.wait(lock, [this] { return m_drained; });
}

void QueueCoordinator::ProcessCompletions()
{
	auto results = m_nntp.TakeCompletions();
	for (const network::nntp::ArticleResult& result : results)
	{
		OnArticleResult(result);
	}
}

NzbInfo* QueueCoordinator::AddNzbFileToQueue(std::unique_ptr<NzbInfo> nzbInfo, NzbInfo* urlInfo, bool addFirst)
{
	debug("Adding NZBFile to queue");

	NzbInfo* addedNzb = nzbInfo.get();

	GuardedDownloadQueue downloadQueue = DownloadQueue::Guard();

	DownloadQueue::Aspect foundAspect = { DownloadQueue::eaNzbFound, downloadQueue, nzbInfo.get(), nullptr };
	downloadQueue->Notify(&foundAspect);

	NzbInfo::EDeleteStatus deleteStatus = nzbInfo->GetDeleteStatus();

	if (deleteStatus != NzbInfo::dsNone)
	{
		bool allPaused = !nzbInfo->GetFileList()->empty();
		for (FileInfo* fileInfo: nzbInfo->GetFileList())
		{
			allPaused &= fileInfo->GetPaused();
			if (g_Options->GetServerMode())
			{
				g_DiskState->DiscardFile(fileInfo->GetId(), true, false, false);
			}
		}
		nzbInfo->SetDeletePaused(allPaused);
	}

	if (deleteStatus == NzbInfo::dsNone)
	{
		if (g_Options->GetDupeCheck() && nzbInfo->GetDupeMode() != dmForce)
		{
			CheckDupeFileInfos(nzbInfo.get());
		}

		if (urlInfo)
		{
			// insert at the URL position
			downloadQueue->GetQueue()->insert(downloadQueue->GetQueue()->Find(urlInfo), std::move(nzbInfo));
		}
		else
		{
			downloadQueue->GetQueue()->Add(std::move(nzbInfo), addFirst);
		}
	}
	else
	{
		// temporary adding to queue in order for listeners to see it
		downloadQueue->GetQueue()->Add(std::move(nzbInfo), true);
	}

	if (urlInfo)
	{
		addedNzb->SetId(urlInfo->GetId());
		downloadQueue->GetQueue()->Remove(urlInfo);
	}

	if (deleteStatus == NzbInfo::dsNone)
	{
		addedNzb->PrintMessage(Message::mkInfo, "Collection %s added to queue", addedNzb->GetName());
	}

	if (deleteStatus != NzbInfo::dsManual)
	{
		DownloadQueue::Aspect addedAspect = { DownloadQueue::eaNzbAdded, downloadQueue, addedNzb, nullptr };
		downloadQueue->Notify(&addedAspect);
	}

	// Not every listener reorders on add (ParCheck=force does not), so the new NZB's rank is checked here too.
	if (deleteStatus == NzbInfo::dsNone)
	{
		WithdrawWaitingArticles(downloadQueue);
	}

	if (deleteStatus != NzbInfo::dsNone)
	{
		// in a case if none of listeners did already delete the temporary object - we do it ourselves
		downloadQueue->GetQueue()->Remove(addedNzb);
		if (!downloadQueue->GetHistory()->Find(addedNzb->GetId()))
		{
			addedNzb = nullptr;
		}
	}

	downloadQueue->Save();

	return addedNzb;
}

void QueueCoordinator::CheckDupeFileInfos(NzbInfo* nzbInfo)
{
	debug("CheckDupeFileInfos");

	RawFileList dupeList;

	int index1 = 0;
	for (FileInfo* fileInfo : nzbInfo->GetFileList())
	{
		index1++;
		bool dupe = false;
		int index2 = 0;
		for (FileInfo* fileInfo2 : nzbInfo->GetFileList())
		{
			index2++;
			if (fileInfo != fileInfo2 &&
				!strcmp(fileInfo->GetFilename(), fileInfo2->GetFilename()) &&
				(fileInfo->GetSize() < fileInfo2->GetSize() ||
				 (fileInfo->GetSize() == fileInfo2->GetSize() && index2 < index1)))
			{
				// If more than two files have same filename we don't filter them out since that
				// naming might be intentional and correct filenames must be read from article bodies.
				int dupeCount = (int)std::count_if(nzbInfo->GetFileList()->begin(), nzbInfo->GetFileList()->end(),
					[fileInfo2](std::unique_ptr<FileInfo>& fileInfo3)
					{
						return !strcmp(fileInfo3->GetFilename(), fileInfo2->GetFilename());
					});
				if (dupeCount == 2)
				{
					warn("File \"%s\" appears twice in collection, adding only the biggest file", fileInfo->GetFilename());
					dupe = true;
					break;
				}
			}
		}
		if (dupe)
		{
			dupeList.push_back(fileInfo);
			continue;
		}
	}

	for (FileInfo* fileInfo : dupeList)
	{
		int fileId = fileInfo->GetId();
		nzbInfo->UpdateDeletedStats(fileInfo);
		nzbInfo->GetFileList()->Remove(fileInfo);
		if (g_Options->GetServerMode())
		{
			g_DiskState->DiscardFile(fileId, true, false, false);
		}
	}
}

void QueueCoordinator::Stop() noexcept
{
	if (m_stopping.exchange(true))
	{
		return;
	}

	try
	{
		debug("Canceling article downloads");
		{
			GuardedDownloadQueue guard = DownloadQueue::Guard();
			std::vector<int64_t> fileIds;
			fileIds.reserve(m_outstanding.size());
			for (const auto& entry : m_outstanding)
			{
				fileIds.push_back(entry.second.fileInfo->GetId());
			}
			std::ranges::sort(fileIds);
			fileIds.erase(std::unique(fileIds.begin(), fileIds.end()), fileIds.end());
			if (!fileIds.empty())
			{
				m_nntp.CancelFiles(fileIds);
			}
		}
		debug("Article downloads are canceled");

		// the canceled results reach the pump, which reports the drain
		WakeUp();
		WaitDrained();

		CloseExecutor();
		// The throttled save leaves up to SAVE_INTERVAL of counters unsaved, so the exit saves them first: a throw in
		// the queue saves below must not skip them.
		g_StatMeter->Save();
		// The work gate is closed, so the final partial save must not start an async progress commit.
		SaveAllPartialState(false);
		SaveQueueIfChanged();
		// A full save deferred by an in-flight progress commit could not post on the closed gate; save it now.
		{
			GuardedDownloadQueue downloadQueue = DownloadQueue::Guard();
			if (m_progressGate.TakePendingFullSave())
			{
				downloadQueue->Save();
			}
		}
		SaveAllFileState();
	}
	catch (const std::exception& e)
	{
		error("QueueCoordinator stop failed: %s", e.what());
	}

	debug("Exiting QueueCoordinator-loop");
}

// The scan's pairwise rules. An NZB outranks another by its ExtraPriority files, then by NZB priority; a file outranks
// another by its ExtraPriority flag, then by the priority of its NZB. PickNextFile and ServedBefore both use them.
namespace
{

// A forced NZB overrides every other rule; the rest of the order is decided by ExtraPriority, then by priority.
bool NzbOutranks(NzbInfo* nzbInfo, NzbInfo* other)
{
	if (nzbInfo->GetForcePriority() != other->GetForcePriority())
	{
		return nzbInfo->GetForcePriority();
	}
	return (nzbInfo->HasExtraPriority() == other->HasExtraPriority() && nzbInfo->GetPriority() > other->GetPriority()) ||
		nzbInfo->HasExtraPriority() > other->HasExtraPriority();
}

bool FileOutranks(FileInfo* fileInfo, FileInfo* other)
{
	NzbInfo* nzbInfo = fileInfo->GetNzbInfo();
	NzbInfo* otherNzb = other->GetNzbInfo();
	if (nzbInfo->GetForcePriority() != otherNzb->GetForcePriority())
	{
		return nzbInfo->GetForcePriority();
	}
	return (fileInfo->GetExtraPriority() == other->GetExtraPriority() &&
			nzbInfo->GetPriority() > otherNzb->GetPriority()) ||
		   fileInfo->GetExtraPriority() > other->GetExtraPriority();
}

} // namespace

// The file the scan serves next, without moving any cursor. Files whose exhausted mark is this pass are skipped.
// busyFile: the first file with downloads in flight in the highest-ranked eligible forced NZB; the caller weighs it
// against the pick. Only a forced NZB holds back the others: with any other priority, the connections its last articles
// do not need would be idle, e.g. while a slow backup server delivers them.
FileInfo* QueueCoordinator::PickNextFile(DownloadQueue* downloadQueue, uint64_t pass, time_t curDate,
	FileInfo*& propagationWaitFile, FileInfo*& busyFile)
{
	FileInfo* fileInfo = nullptr;
	propagationWaitFile = nullptr;
	busyFile = nullptr;

	for (NzbInfo* nzbInfo : downloadQueue->GetQueue())
	{
		bool nzbHigherPriority = fileInfo && NzbOutranks(nzbInfo, fileInfo->GetNzbInfo());

		bool nzbPaused = nzbInfo->GetFileList()->size() - nzbInfo->GetPausedFileCount() <= 0;

		const bool heldByGate = (g_WorkState->GetPauseDownload() || g_WorkState->GetQuotaReached()) && !nzbInfo->GetForcePriority();
		// Its desired server refuses dials for now: its articles wait, and the NZBs behind it are served.
		const bool heldByServer = nzbInfo->HasDesiredServer() && !m_nntp.ServerMayDial(nzbInfo->GetDesiredServerId());
		if (nzbPaused || heldByGate || heldByServer)
		{
			continue;
		}
		bool outranksPick = !fileInfo || nzbHigherPriority;

		for (FileInfo* fileInfo1 : nzbInfo->GetFileList())
		{
			bool alreadyChecked = fileInfo1->GetExhaustedPass() == pass;

			bool propagationWait = IsPropagationWait(fileInfo1->GetTime(), g_Options->GetPropagationDelay(), curDate);

			bool startable = !fileInfo1->GetPaused() && !fileInfo1->GetDeleted() && !propagationWait;
			if (startable && nzbInfo->GetForcePriority() && fileInfo1->GetActiveDownloads() > 0 &&
				(!busyFile || NzbOutranks(nzbInfo, busyFile->GetNzbInfo())))
			{
				busyFile = fileInfo1;
			}

			if (!outranksPick)
			{
				continue;
			}

			bool higherPriority = fileInfo && FileOutranks(fileInfo1, fileInfo);

			if (!alreadyChecked && !propagationWait && !fileInfo1->GetPaused() &&
				!fileInfo1->GetDeleted() && (!fileInfo || higherPriority))
			{
				fileInfo = fileInfo1;
			}

			if (!alreadyChecked && propagationWait && !fileInfo1->GetPaused() && !fileInfo1->GetDeleted() &&
				(!propagationWaitFile || fileInfo1->GetTime() < propagationWaitFile->GetTime()))
			{
				propagationWaitFile = fileInfo1;
			}
		}
	}

	return fileInfo;
}

/*
 * Returns next article for download.
 */
bool QueueCoordinator::GetNextArticle(DownloadQueue* downloadQueue, FileInfo*& fileInfo, ArticleInfo*& articleInfo,
									  int& articleIndex)
{
	// find an unpaused file with the highest priority, then take the next article from the file.
	// if the file doesn't have any articles left for download, we store that fact and search again,
	// ignoring all files which were previously marked as not having any articles.

	// special case: if the file has ExtraPriority-flag set, it has the highest priority.

	const uint64_t pass = ++m_scanPass;
	time_t curDate = Util::CurrentTime();

	for (;;)
	{
		FileInfo* propagationWaitFile = nullptr;
		FileInfo* busyFile = nullptr;
		fileInfo = PickNextFile(downloadQueue, pass, curDate, propagationWaitFile, busyFile);
		// A forced NZB with downloads in flight keeps the connections: the pick waits for it.
		if (fileInfo && busyFile && NzbOutranks(busyFile->GetNzbInfo(), fileInfo->GetNzbInfo()))
		{
			fileInfo = nullptr;
			propagationWaitFile = nullptr;
		}

		if (!fileInfo)
		{
			// there are no more files for download
			if (propagationWaitFile && propagationWaitFile->GetId() != m_propagationWaitLoggedId)
			{
				// log once per idle period, otherwise the queue looks stuck without any explanation
				m_propagationWaitLoggedId = propagationWaitFile->GetId();
				int waitSec = (int)propagationWaitFile->GetTime() + g_Options->GetPropagationDelay() - (int)curDate;
				propagationWaitFile->GetNzbInfo()->PrintMessage(Message::mkDetail,
					"Holding %s%c%s due to PropagationDelay: posted %i min ago, download starts in %i min",
					propagationWaitFile->GetNzbInfo()->GetName(), PATH_SEPARATOR, propagationWaitFile->GetFilename(),
					(int)(curDate - propagationWaitFile->GetTime()) / 60, waitSec / 60 + 1);
			}
			break;
		}

		if (g_Options->GetDirectRename() && !g_Options->GetSkipWrite() && !fileInfo->GetNzbInfo()->GetSkipDiskWrite() &&
			fileInfo->GetNzbInfo()->GetDirectRenameStatus() <= NzbInfo::tsRunning &&
			!fileInfo->GetNzbInfo()->GetAllFirst() &&
			GetNextFirstArticle(fileInfo->GetNzbInfo(), fileInfo, articleInfo))
		{
			articleIndex = 0; // GetNextFirstArticle always takes articles->at(0)
			m_propagationWaitLoggedId = 0;
			return true;
		}

		ArticleList* articles = fileInfo->GetArticles();
		if (articles->empty() && g_Options->GetServerMode())
		{
			g_DiskState->LoadArticles(fileInfo);
			LoadPartialState(fileInfo);
			fileInfo->SetFirstUndefinedArticle(0);
		}

		// resume at the first article not started yet; the cursor is reset when an article goes back to the queue
		int index = fileInfo->GetFirstUndefinedArticle();
		if (index < 0 || index > (int)articles->size())
		{
			index = 0; // the article list was rebuilt behind the cursor
		}
		for (; index < (int)articles->size(); index++)
		{
			if ((*articles)[index]->GetStatus() == ArticleInfo::aiUndefined)
			{
				fileInfo->SetFirstUndefinedArticle(index);
				articleIndex = index;
				articleInfo = (*articles)[index].get();
				m_propagationWaitLoggedId = 0;
				return true;
			}
		}
		fileInfo->SetFirstUndefinedArticle((int)articles->size());

		// the file doesn't have any articles left for download
		fileInfo->SetExhaustedPass(pass);
	}

	return false;
}

bool QueueCoordinator::IsPropagationWait(time_t postTime, int propagationDelay, time_t curDate)
{
	return propagationDelay > 0 && (int)postTime + propagationDelay >= (int)curDate;
}

bool QueueCoordinator::GetNextFirstArticle(NzbInfo* nzbInfo, FileInfo* &fileInfo, ArticleInfo* &articleInfo)
{
	// find a file not renamed yet; a file still in its propagation delay waits like it does for the scan
	const time_t curDate = Util::CurrentTime();
	const int propagationDelay = g_Options->GetPropagationDelay();
	for (FileInfo* fileInfo1 : nzbInfo->GetFileList())
	{
		if (!fileInfo1->GetFilenameConfirmed() && !IsPropagationWait(fileInfo1->GetTime(), propagationDelay, curDate))
		{
			if (fileInfo1->GetArticles()->empty() && g_Options->GetServerMode())
			{
				g_DiskState->LoadArticles(fileInfo1);
				LoadPartialState(fileInfo1);
				fileInfo1->SetFirstUndefinedArticle(0);
			}
			if (!fileInfo1->GetArticles()->empty())
			{
				ArticleInfo* article = fileInfo1->GetArticles()->at(0).get();
				if (article->GetStatus() == ArticleInfo::aiUndefined)
				{
					fileInfo = fileInfo1;
					articleInfo = article;
					nzbInfo->SetDirectRenameStatus(NzbInfo::tsRunning);
					return true;
				}
			}
		}
	}

	// no more files for renaming remained
	nzbInfo->SetAllFirst(true);

	return false;
}

QueueCoordinator::ArticleLog& QueueCoordinator::GetArticleLog(FileInfo* fileInfo)
{
	auto found = m_articleLogs.find(fileInfo->GetId());
	if (found != m_articleLogs.end())
	{
		return found->second;
	}

	ArticleLog& log = m_articleLogs[fileInfo->GetId()];
	log.written = std::make_shared<network::nntp::WrittenRanges>();
	for (const auto& article : *fileInfo->GetArticles())
	{
		log.maxFileSize += article->GetSize();
		if (article->GetStatus() == ArticleInfo::aiFinished)
		{
			log.written->Add(article->GetSegmentOffset(), article->GetSegmentSize());
		}
	}
	return log;
}

bool QueueCoordinator::StartArticleDownload(FileInfo* fileInfo, ArticleInfo* articleInfo, int articleIndex)
{
	NzbInfo* nzbInfo = fileInfo->GetNzbInfo();

	auto writer = std::make_shared<ArticleWriter>(m_openFiles);
	writer->SetFileInfo(fileInfo);
	writer->SetArticleInfo(articleInfo);
	writer->SetTarget(ArticleTargetSnapshot::Take(fileInfo));
	BString<1024> infoName("%s%c%s [%i/%i]", nzbInfo->GetName(), PATH_SEPARATOR, fileInfo->GetFilename(),
						   articleInfo->GetPartNumber(), (int)fileInfo->GetArticles()->size());
	writer->SetInfoName(std::string(infoName));

	std::shared_ptr<ArticleContentAnalyzer> analyzer;
	if (articleInfo->GetPartNumber() == 1 && g_Options->GetDirectRename() && !g_Options->GetRawArticle())
	{
		analyzer = m_directRenamer.MakeArticleContentAnalyzer();
		analyzer->Reset();
	}

	network::nntp::ArticleJob job;
	job.fileId = fileInfo->GetId();
	job.messageId = articleInfo->GetMessageId();
	job.groups.assign(fileInfo->GetGroups()->begin(), fileInfo->GetGroups()->end());
	job.fileTime = fileInfo->GetTime();
	job.desiredServerId = nzbInfo->HasDesiredServer() ? nzbInfo->GetDesiredServerId() : 0;
	job.force = nzbInfo->GetForcePriority();
	job.extraPriority = fileInfo->GetExtraPriority();
	// Only GetNextFirstArticle starts an article of a paused file, and only its first article is the rename's probe.
	job.directRenameProbe = fileInfo->GetPaused() && articleIndex == 0 && !fileInfo->GetFilenameConfirmed();
	job.encodedBytes = articleInfo->GetSize();

	const ArticleLog& log = GetArticleLog(fileInfo);
	job.maxFileSize = log.maxFileSize;
	job.written = log.written;

	job.output = std::make_shared<ArticleWriterOutput>(writer, analyzer);
	// Created on the control executor; every later job of the same article reuses it.
	if (!articleInfo->GetDiskLane())
	{
		articleInfo->SetDiskLane(std::make_shared<std::atomic<size_t>>(UNBOUND_LANE));
	}
	job.diskLane = articleInfo->GetDiskLane();
	job.triedServers = articleInfo->GetTriedServers();

	uint64_t token = m_nextToken++;
	job.token = token;
	if (!m_nntp.Submit(std::move(job)))
	{
		return false;
	}

	articleInfo->SetStatus(ArticleInfo::aiRunning);
	fileInfo->SetActiveDownloads(fileInfo->GetActiveDownloads() + 1);
	nzbInfo->SetActiveDownloads(nzbInfo->GetActiveDownloads() + 1);
	m_outstanding[token] = {fileInfo, articleInfo, articleIndex, writer, analyzer};
	if (fileInfo->GetPaused())
	{
		debug("Article %s of paused file %d started, file downloads %d", articleInfo->GetMessageId(), fileInfo->GetId(),
			  fileInfo->GetActiveDownloads());
	}
	return true;
}

void QueueCoordinator::Update(Subject* caller, void*)
{
	if (caller == g_WorkState)
	{
		debug("Notification from WorkState received");
		ApplyWorkState();
		// Unchanged values notify too (StatMeter does it every minute): only a pause change moves the leader.
		const unsigned pauseState = (g_WorkState->GetPauseDownload() || g_WorkState->GetQuotaReached() ? 1U : 0U) |
			(g_WorkState->GetTempPauseDownload() ? 2U : 0U);
		const bool leaderInputsChanged = m_leaderPauseState.exchange(pauseState, std::memory_order_acq_rel) != pauseState;
		debug("Work state notification: pause state %u, %s", pauseState,
			   leaderInputsChanged ? "changed, queued articles behind the leader are withdrawn" : "unchanged");
		if (leaderInputsChanged)
		{
			m_workStateChanged.store(true, std::memory_order_release);
		}
		WakeUp();
	}
}

void QueueCoordinator::ApplyWorkState()
{
	m_nntp.SetSpeedLimit(static_cast<size_t>(std::max(0, g_WorkState->GetSpeedLimit())));
	m_nntp.SetPaused(g_WorkState->GetPauseDownload() || g_WorkState->GetQuotaReached(),
					 g_WorkState->GetTempPauseDownload());
}

namespace
{

// Article label in the log: nzb/file [part/total].
std::string ArticleLogName(NzbInfo* nzbInfo, FileInfo* fileInfo, ArticleInfo* articleInfo)
{
	BString<1024> name("%s%c%s [%i/%i]", nzbInfo->GetName(), PATH_SEPARATOR, fileInfo->GetFilename(),
					   articleInfo->GetPartNumber(), (int)fileInfo->GetArticles()->size());
	return std::string(name);
}

// A file with its position in the queue: the scan visits files in this order.
struct ScanRank
{
	FileInfo* file;
	size_t position;
};

// Whether the scan serves a before b, when both have waiting articles. The earlier file is compared first; the later
// one replaces it only when its NZB is entered (an NZB is entered when it outranks the earlier file's NZB) and it
// outranks the earlier file.
bool ServedBefore(const ScanRank& a, const ScanRank& b)
{
	if (a.position == b.position)
	{
		return false;
	}
	const ScanRank& first = a.position < b.position ? a : b;
	const ScanRank& second = a.position < b.position ? b : a;
	NzbInfo* firstNzb = first.file->GetNzbInfo();
	NzbInfo* secondNzb = second.file->GetNzbInfo();
	const bool entered = firstNzb == secondNzb || NzbOutranks(secondNzb, firstNzb);
	const bool secondWins = entered && FileOutranks(second.file, first.file);
	return (secondWins ? second : first).position == a.position;
}

// Read-only, unlike the scan: GetNextArticle also moves cursors and the direct-rename state, which only the pump may do.
// GetNextArticle takes the first article of every file of an NZB before its other articles while renames are pending.
bool FirstArticlesPending(NzbInfo* nzbInfo)
{
	return g_Options->GetDirectRename() && !g_Options->GetSkipWrite() && !nzbInfo->GetSkipDiskWrite() &&
		nzbInfo->GetDirectRenameStatus() <= NzbInfo::tsRunning && !nzbInfo->GetAllFirst();
}

bool HasWaitingArticle(FileInfo* fileInfo)
{
	const ArticleList* articles = fileInfo->GetArticles();
	if (articles->empty())
	{
		// Server mode loads the article list on the first scan, so an empty list means "not loaded yet", not "no articles".
		return g_Options->GetServerMode();
	}
	const int size = (int)articles->size();
	int cursor = fileInfo->GetFirstUndefinedArticle();
	if (cursor < 0 || cursor > size)
	{
		cursor = 0;
	}
	return std::any_of(articles->begin() + cursor, articles->end(),
					   [](const auto& article) { return article->GetStatus() == ArticleInfo::aiUndefined; });
}

std::string ServerNameOf(int serverId)
{
	for (const std::unique_ptr<NewsServer>& server : *g_ServerPool->GetServers())
	{
		if (server->GetId() == serverId)
		{
			return server->GetName();
		}
	}
	return serverId == 0 ? std::string("any server") : "server " + std::to_string(serverId);
}

void LogArticleOutcome(const std::string& articleName, const std::string& serverName,
					   const network::nntp::ArticleReport& report, bool finished, bool retry)
{
	if (finished)
	{
		detail("Successfully downloaded %s @ %s", articleName.c_str(), serverName.c_str());
	}
	else if (retry && report.outcome == network::nntp::ArticleOutcome::Canceled)
	{
		debug("Download %s cancelled, will retry", articleName.c_str());
	}
	else if (retry && report.error == network::Error::DiskWriteFailed)
	{
		detail("Could not write %s to disk, download postponed", articleName.c_str());
	}
	else if (retry)
	{
		warn("Out of memory, download %s postponed", articleName.c_str());
	}
	else
	{
		detail("Article %s @ %s failed: %s", articleName.c_str(), serverName.c_str(),
			   network::nntp::ReplyDetail(report.reply, report.error).c_str());
	}
}

void CountSuccess(FileInfo* fileInfo, NzbInfo* nzbInfo, ArticleInfo* articleInfo)
{
	articleInfo->SetStatus(ArticleInfo::aiFinished);
	nzbInfo->SetDownloadedSize(nzbInfo->GetDownloadedSize() + articleInfo->GetSize());
	// Written outcome is reported after the article's lane ops settled, so no attempt can need the lane again.
	articleInfo->SetDiskLane(nullptr);
	articleInfo->SetTriedServers({});
	fileInfo->SetSuccessSize(fileInfo->GetSuccessSize() + articleInfo->GetSize());
	nzbInfo->SetCurrentSuccessSize(nzbInfo->GetCurrentSuccessSize() + articleInfo->GetSize());
	nzbInfo->SetParCurrentSuccessSize(nzbInfo->GetParCurrentSuccessSize() + (fileInfo->GetParFile() ? articleInfo->GetSize() : 0));
	fileInfo->SetSuccessArticles(fileInfo->GetSuccessArticles() + 1);
	nzbInfo->SetCurrentSuccessArticles(nzbInfo->GetCurrentSuccessArticles() + 1);
}

void CountFailure(FileInfo* fileInfo, NzbInfo* nzbInfo, ArticleInfo* articleInfo)
{
	articleInfo->SetStatus(ArticleInfo::aiFailed);
	fileInfo->SetFailedSize(fileInfo->GetFailedSize() + articleInfo->GetSize());
	nzbInfo->SetCurrentFailedSize(nzbInfo->GetCurrentFailedSize() + articleInfo->GetSize());
	nzbInfo->SetParCurrentFailedSize(nzbInfo->GetParCurrentFailedSize() + (fileInfo->GetParFile() ? articleInfo->GetSize() : 0));
	fileInfo->SetFailedArticles(fileInfo->GetFailedArticles() + 1);
	nzbInfo->SetCurrentFailedArticles(nzbInfo->GetCurrentFailedArticles() + 1);
}

void ReturnToQueue(FileInfo* fileInfo, NzbInfo* nzbInfo, ArticleInfo* articleInfo, int articleIndex)
{
	articleInfo->SetStatus(ArticleInfo::aiUndefined);
	// the article was started before the cursor, so the next scan must consider it again
	if (articleIndex >= 0)
	{
		fileInfo->SetFirstUndefinedArticle(std::min(fileInfo->GetFirstUndefinedArticle(), articleIndex));
	}
	if (articleInfo->GetPartNumber() == 1)
	{
		nzbInfo->SetAllFirst(false);
	}
}

// An article that is finished or failed for good no longer counts as remaining.
void CountSettled(FileInfo* fileInfo, NzbInfo* nzbInfo, ArticleInfo* articleInfo,
				  const std::vector<network::nntp::ServerAttempt>& attempts)
{
	fileInfo->SetRemainingSize(fileInfo->GetRemainingSize() - articleInfo->GetSize());
	nzbInfo->SetRemainingSize(nzbInfo->GetRemainingSize() - articleInfo->GetSize());
	if (fileInfo->GetPaused())
	{
		nzbInfo->SetPausedSize(nzbInfo->GetPausedSize() - articleInfo->GetSize());
	}
	fileInfo->SetCompletedArticles(fileInfo->GetCompletedArticles() + 1);

	// One count per server: its last answer.
	ServerStatList articleStats;
	for (const network::nntp::ServerAttempt& attempt : attempts)
	{
		articleStats.StatOp(attempt.serverId, attempt.success ? 1 : 0, attempt.success ? 0 : 1, ServerStatList::soSet);
	}
	fileInfo->GetServerStats()->ListOp(&articleStats, ServerStatList::soAdd);
	nzbInfo->GetCurrentServerStats()->ListOp(&articleStats, ServerStatList::soAdd);
	fileInfo->SetPartialChanged(true);
}

// Takes the name read from the article unless the NZB name looks better. True when a file of that name already
// exists and DupeCheck wants this download dropped.
bool ConfirmFilename(FileInfo* fileInfo, NzbInfo* nzbInfo, const std::string& articleName)
{
	// in "FileNaming=auto"-mode prefer filename from nzb-file to filename read from article
	// if the name from article seems to be obfuscated
	const bool useFilenameFromArticle =
		g_Options->GetFileNaming() == Options::nfArticle ||
		(g_Options->GetFileNaming() == Options::nfAuto && !Deobfuscation::IsExcessivelyObfuscated(articleName) &&
		 !nzbInfo->GetManyDupeFiles());
	if (useFilenameFromArticle)
	{
		fileInfo->SetFilename(articleName.c_str());
		fileInfo->MakeValidFilename();
	}
	fileInfo->SetFilenameConfirmed(true);
	return g_Options->GetDupeCheck() && nzbInfo->GetDupeMode() != dmForce && !nzbInfo->GetManyDupeFiles() &&
		FileSystem::FileExists(BString<1024>("%s%c%s", nzbInfo->GetDestDir(), PATH_SEPARATOR, fileInfo->GetFilename()));
}

} // namespace

void QueueCoordinator::OnArticleResult(const network::nntp::ArticleResult& result)
{
	debug("Article downloaded");

	FileInfo* fileInfo = nullptr;
	std::shared_ptr<ArticleWriter> writer;
	bool completeFileParts = false;

	{
		GuardedDownloadQueue downloadQueue = DownloadQueue::Guard();

		auto it = m_outstanding.find(result.token);
		if (it == m_outstanding.end())
		{
			return;
		}
		OutstandingArticle outstanding = std::move(it->second);
		m_outstanding.erase(it);

		fileInfo = outstanding.fileInfo;
		writer = outstanding.writer;
		std::shared_ptr<ArticleContentAnalyzer> analyzer = outstanding.analyzer;
		NzbInfo* nzbInfo = fileInfo->GetNzbInfo();
		ArticleInfo* articleInfo = outstanding.articleInfo;
		const auto& report = result.report;
		if (report.outcome != network::nntp::ArticleOutcome::Ok || fileInfo->GetPaused())
		{
			debug("Article result for file %d: %s (paused: %s, active downloads: %d)", fileInfo->GetId(),
				   std::string(network::nntp::ToString(report.outcome)).c_str(), fileInfo->GetPaused() ? "yes" : "no",
				   fileInfo->GetActiveDownloads());
		}
		bool finished = report.outcome == network::nntp::ArticleOutcome::Ok;
		// Out of memory and a refused disk write are not the article's fault: it goes back to the queue like a
		// canceled one.
		const bool diskFailed = report.error == network::Error::DiskWriteFailed;
		bool retry = report.outcome == network::nntp::ArticleOutcome::Canceled ||
					 (report.outcome == network::nntp::ArticleOutcome::Failed &&
					  (diskFailed || report.error == network::Error::ResourceExhausted));
		if (retry)
		{
			articleInfo->SetTriedServers(result.triedServers);
		}
		bool fileCompleted = false;
		const std::string articleName = ArticleLogName(nzbInfo, fileInfo, articleInfo);
		const std::string serverName = ServerNameOf(result.serverId);
		LogArticleOutcome(articleName, serverName, report, finished, retry);

		if (finished)
		{
			// Recorded before the status, so the ranges already cover the article when it becomes finished.
			ArticleLog& log = GetArticleLog(fileInfo);
			log.written->Add(articleInfo->GetSegmentOffset(), articleInfo->GetSegmentSize());
			CountSuccess(fileInfo, nzbInfo, articleInfo);
		}
		else if (!retry)
		{
			CountFailure(fileInfo, nzbInfo, articleInfo);
		}
		else
		{
			ReturnToQueue(fileInfo, nzbInfo, articleInfo, outstanding.articleIndex);
			if (diskFailed)
			{
				PauseOnDiskError(downloadQueue, nzbInfo);
			}
		}

		if (!retry)
		{
			CountSettled(fileInfo, nzbInfo, articleInfo, result.attempts);
			fileCompleted = (int)fileInfo->GetArticles()->size() == fileInfo->GetCompletedArticles();
		}

		// Bytes are counted as they arrive; here only each server's answer.
		for (const network::nntp::ServerAttempt& attempt : result.attempts)
		{
			ServerVolume::Stats stats;
			stats.bytes = 0;
			stats.articles.success = attempt.success ? 1 : 0;
			stats.articles.failed = attempt.success ? 0 : 1;
			g_StatMeter->AddServerStats(stats, attempt.serverId);
		}

		if (!fileInfo->GetFilenameConfirmed() && finished && !report.meta.name.empty() &&
			ConfirmFilename(fileInfo, nzbInfo, report.meta.name))
		{
			warn("File \"%s\" seems to be duplicate, cancelling download and deleting file from queue", fileInfo->GetFilename());
			fileCompleted = false;
			fileInfo->SetDupeDeleted(true);
			DeleteQueueEntry(downloadQueue, fileInfo);
		}

		if (analyzer && finished)
		{
			m_directRenamer.ArticleDownloaded(downloadQueue, fileInfo, articleInfo, analyzer.get());
		}

		CheckHealth(downloadQueue, fileInfo);

		if (nzbInfo->GetParking() && fileInfo->GetActiveDownloads() == 1 && !fileInfo->GetDupeDeleted())
		{
			fileCompleted = true;
		}

		completeFileParts = fileCompleted && (!fileInfo->GetDeleted() || nzbInfo->GetParking());

		if (!completeFileParts)
		{
			DeleteDownloader(downloadQueue, fileInfo, false);
		}
	}

	if (completeFileParts)
	{
		// all jobs done
		CompleteFile(*writer, fileInfo);
	}
}

// A forced NZB ignores the queue's pause, so it is paused itself.
void QueueCoordinator::PauseOnDiskError(DownloadQueue* downloadQueue, NzbInfo* nzbInfo)
{
	if (m_stopping)
	{
		return;
	}
	ArticleWriter::PauseDownloadOnDiskError();
	if (nzbInfo->GetForcePriority())
	{
		downloadQueue->EditEntry(nzbInfo->GetId(), DownloadQueue::eaGroupPause, nullptr);
	}
}

void QueueCoordinator::FinishCompletion(FileCompletion& completion, FileInfo* fileInfo, const CompletionResult& result)
{
	completion.ApplyResult(result);

	GuardedDownloadQueue downloadQueue = DownloadQueue::Guard();
	if (result.diskFailed)
	{
		NzbInfo* nzbInfo = fileInfo->GetNzbInfo();
		DiscardDownloadedArticles(nzbInfo, fileInfo);
		PauseOnDiskError(downloadQueue, nzbInfo);
		DeleteDownloader(downloadQueue, fileInfo, false);
		return;
	}
	// A file that never reached a successful commit (refused/exception/closed gate/disk failure) still owns its
	// registered output handle and temporary files; discard them before the completed-file removal skips cleanup.
	if (result.failAll && !result.committed)
	{
		DiscardTempFiles(fileInfo);
	}
	DeleteDownloader(downloadQueue, fileInfo, true);
}

// Runs on the executor. The snapshot is taken and the pending count is raised before the work gate is entered; the
// coroutine owns the ticket across the worker await and the executor continuation, so Stop waits for both. A closed gate,
// a refused worker or a worker exception applies a failed result on the executor without running disk work inline.
// The caller must not hold the queue guard: a refusal or exception may resume the coroutine inline until its first
// suspension. FinishCompletion takes the guard itself.
void QueueCoordinator::CompleteFile(ArticleWriter& writer, FileInfo* fileInfo)
{
	auto completion = std::make_shared<FileCompletion>(writer);
	auto job = std::make_shared<CompletionJob>(completion->Snapshot());
	auto pendingEnded = std::make_shared<std::atomic<bool>>(false);
	auto releasePending = [this, pendingEnded]
	{
		if (!pendingEnded->exchange(true, std::memory_order_acq_rel))
		{
			--m_pendingCompletions;
			WakeUp();
		}
	};
	++m_pendingCompletions;
	std::optional<async::WorkGate::Ticket> ticket;
	std::string startError;
	try
	{
		auto entered = m_work.Enter();
		if (entered)
		{
			ticket.emplace(std::move(*entered));
		}
	}
	catch (const std::exception& e)
	{
		startError = e.what();
	}
	catch (...)
	{
		startError = "unknown exception";
	}
	if (!ticket)
	{
		ScopeExit pendingDone{releasePending};
		FinishCompletion(*completion, fileInfo,
						 FailureCompletion(fileInfo, startError.empty()
													? "queue work gate is closed"
													: std::string("could not start completion: ") + startError));
		return;
	}
	try
	{
		// May start inline when the caller already runs on the executor; its first await yields before FinishCompletion.
		boost::asio::co_spawn(m_executor,
							  CompleteFileOnWorker(job, completion, fileInfo, std::move(*ticket), pendingEnded),
							  boost::asio::detached);
	}
	catch (const std::exception& e)
	{
		ScopeExit pendingDone{releasePending};
		FinishCompletion(*completion, fileInfo,
						 FailureCompletion(fileInfo, std::string("could not start completion: ") + e.what()));
	}
	catch (...)
	{
		ScopeExit pendingDone{releasePending};
		FinishCompletion(*completion, fileInfo,
						 FailureCompletion(fileInfo, "could not start completion: unknown exception"));
	}
}

async::Awaitable<void> QueueCoordinator::CompleteFileOnWorker(std::shared_ptr<CompletionJob> job,
	std::shared_ptr<FileCompletion> completion, FileInfo* fileInfo, async::WorkGate::Ticket ticket,
	std::shared_ptr<std::atomic<bool>> pendingEnded)
{
	static_cast<void>(ticket);
	ScopeExit pendingDone{[this, pendingEnded]
						  {
							  if (!pendingEnded->exchange(true, std::memory_order_acq_rel))
							  {
								  --m_pendingCompletions;
								  WakeUp();
							  }
						  }};
	auto result = std::make_shared<CompletionResult>();
	bool completed = false;
	std::string failure;
	try
	{
		completed = co_await m_worker.Run(
			[job, openFiles = &m_openFiles, result]
			{
				*result = job->RunDisk(*openFiles);
			});
		if (!completed)
		{
			failure = "disk worker refused completion";
		}
	}
	catch (const std::exception& e)
	{
		failure = e.what();
	}
	catch (...)
	{
		failure = "unknown exception";
	}

	CompletionResult applied =
		completed ? std::move(*result) : FailureCompletion(fileInfo, failure);
	FinishCompletion(*completion, fileInfo, applied);
}

// Called under the queue guard, from the executor or another thread. The progress bytes are built here, so they match
// the queue at this call; only the commit (fsync, rename) runs on a disk lane. The gate is taken before the build:
// the build may discard the progress file, which an in-flight rename would otherwise bring back. Every path ends the
// gate exactly once; there is no inline fallback.
void QueueCoordinator::CommitProgress(DownloadQueue* downloadQueue)
{
	if (!m_progressGate.TryBegin())
	{
		return; // the commit in flight repeats the save when it ends
	}

	std::function<bool()> commit;
	try
	{
		commit = g_DiskState->PrepareProgress(downloadQueue);
	}
	catch (...)
	{
		EndProgressCommit();
		throw;
	}
	if (!commit)
	{
		EndProgressCommit();
		return;
	}

	auto ticket = m_work.Enter();
	if (!ticket)
	{
		EndProgressCommit();
		error("Progress commit skipped: queue work gate is closed");
		return;
	}

	std::shared_ptr<std::atomic<bool>> ended;
	try
	{
		ended = std::make_shared<std::atomic<bool>>(false);
		// May start inline when the caller already runs on the executor; the worker await yields before EndProgressCommit,
		// which only posts to the executor. The caller must not hold the queue guard across the await.
		boost::asio::co_spawn(m_executor,
							  RunProgressCommitOnWorker(std::move(commit), std::move(*ticket), ended),
							  boost::asio::detached);
	}
	catch (const std::exception& e)
	{
		if (!ended || !ended->exchange(true, std::memory_order_acq_rel))
		{
			EndProgressCommit();
		}
		error("Could not start progress commit: %s", e.what());
	}
	catch (...)
	{
		if (!ended || !ended->exchange(true, std::memory_order_acq_rel))
		{
			EndProgressCommit();
		}
		error("Could not start progress commit: unknown exception");
	}
}

async::Awaitable<void> QueueCoordinator::RunProgressCommitOnWorker(std::function<bool()> commit,
	async::WorkGate::Ticket ticket, std::shared_ptr<std::atomic<bool>> ended)
{
	static_cast<void>(ticket);
	bool refused = false;
	std::exception_ptr failure;
	try
	{
		const bool ran = co_await m_worker.Run([commit = std::move(commit)]() mutable { commit(); });
		if (!ran)
		{
			refused = true;
		}
	}
	catch (...)
	{
		failure = std::current_exception();
	}

	// The gate ends before a failure is logged, and only once even if spawning threw after starting the coroutine.
	if (!ended->exchange(true, std::memory_order_acq_rel))
	{
		EndProgressCommit();
	}
	if (refused)
	{
		error("Progress commit refused by disk worker");
	}
	else if (failure)
	{
		try
		{
			std::rethrow_exception(failure);
		}
		catch (const std::exception& e)
		{
			error("Progress commit failed: %s", e.what());
		}
		catch (...)
		{
			error("Progress commit failed with an unknown exception");
		}
	}
	co_return;
}

// A save requested during the commit is repeated on the executor from live state. A pending full save runs after the
// commit instead and supersedes dirty progress saves. Nothing is posted once the queue stops: the final saves in Stop
// cover what is left.
void QueueCoordinator::EndProgressCommit()
{
	switch (m_progressGate.End())
	{
	case ProgressCommitGate::EndAction::None:
		break;
	case ProgressCommitGate::EndAction::SaveProgress:
		async::PostCounted(m_work, m_executor, []
		{
			GuardedDownloadQueue downloadQueue = DownloadQueue::Guard();
			downloadQueue->SaveChanged();
		});
		break;
	case ProgressCommitGate::EndAction::SaveFull:
		async::PostCounted(m_work, m_executor, [this]
		{
			GuardedDownloadQueue downloadQueue = DownloadQueue::Guard();
			if (m_progressGate.TakePendingFullSave())
			{
				downloadQueue->Save();
			}
		});
		break;
	}
}

void QueueCoordinator::DeleteDownloader(DownloadQueue* downloadQueue, FileInfo* fileInfo, bool fileCompleted)
{
	NzbInfo* nzbInfo = fileInfo->GetNzbInfo();
	bool hasOtherDownloaders = fileInfo->GetActiveDownloads() > 1;
	bool deleteFileObj = fileCompleted || (fileInfo->GetDeleted() && !hasOtherDownloaders);

	fileInfo->SetActiveDownloads(fileInfo->GetActiveDownloads() - 1);
	nzbInfo->SetActiveDownloads(nzbInfo->GetActiveDownloads() - 1);
	if (fileInfo->GetPaused())
	{
		debug("Downloader of paused file %d released: file downloads %d, group downloads %d", fileInfo->GetId(),
			   fileInfo->GetActiveDownloads(), nzbInfo->GetActiveDownloads());
	}

	if (deleteFileObj)
	{
		int nzbId = nzbInfo->GetId();
		DeleteFileInfo(downloadQueue, fileInfo, fileCompleted);
		if (NzbInfo* nzb = downloadQueue->GetQueue()->Find(nzbId))
		{
			nzb->SetChanged(true);
			downloadQueue->SaveChanged();
		}
	}
	else if (nzbInfo->GetActiveDownloads() == 0)
	{
		// the file is kept, so no file aspect follows (DeleteFileInfo publishes for the deleted case): the group may
		// be complete without it
		DiscardDirectRenameIfDownloaded(nzbInfo);
		debug("Group %s has no active downloads: completed %s, success size %lld, par success size %lld",
			   nzbInfo->GetName(), nzbInfo->IsDownloadCompleted(true) ? "yes" : "no",
			   (long long)nzbInfo->GetCurrentSuccessSize(), (long long)nzbInfo->GetParCurrentSuccessSize());
		DownloadQueue::Aspect aspect = { DownloadQueue::eaNzbDownloadsEnded, downloadQueue, nzbInfo, nullptr };
		downloadQueue->Notify(&aspect);
	}
}

void QueueCoordinator::DiscardDirectRenameIfDownloaded(NzbInfo* nzbInfo)
{
	if (nzbInfo->GetDirectRenameStatus() == NzbInfo::tsRunning &&
		!nzbInfo->GetDeleting() && nzbInfo->IsDownloadCompleted(true))
	{
		DiscardDirectRename(nzbInfo);
	}
}

void QueueCoordinator::DeleteFileInfo(DownloadQueue* downloadQueue, FileInfo* fileInfo, bool completed)
{
	m_articleLogs.erase(fileInfo->GetId());
	m_nntp.ForgetFile(fileInfo->GetId());
	// waits for the cache to finish flushing this file; the flush does not need the download queue
	g_ArticleCache->WaitForFlushOf(fileInfo);

	NzbInfo* nzbInfo = fileInfo->GetNzbInfo();
	// A group removed for health keeps its file state like a parked one, so retrying it from history can re-download
	// the failed articles.
	const bool keptForRetry = nzbInfo->KeepsFilesForRetry();
	// The state saved for a kept file marks its cached articles finished, so their data must reach disk first.
	// Runs under the queue lock: no flush of this file can be in progress, and the flush does not take the queue.
	if (keptForRetry && !completed && fileInfo->GetCachedArticles() > 0)
	{
		ArticleWriter writer(m_openFiles);
		writer.SetFileInfo(fileInfo);
		writer.SetTarget(ArticleTargetSnapshot::Take(fileInfo));
		writer.SetInfoName(fileInfo->GetFilename());
		writer.FlushCache();
	}
	bool fileDeleted = fileInfo->GetDeleted();

	// The NZB may have been renamed after the file completion and before this registration; the output follows it.
	if (completed && !fileInfo->GetOutputFilename().empty() &&
		!nzbInfo->IsUnderDestDir(fileInfo->GetOutputFilename().c_str()))
	{
		FileCompletion::MoveOutputToDestDir(fileInfo);
	}

	fileInfo->SetDeleted(true);

	if (completed || nzbInfo->GetDeleting())
	{
		nzbInfo->UpdateCompletedStats(fileInfo);
	}
	else
	{
		nzbInfo->UpdateDeletedStats(fileInfo);
	}

	CompletedFile::EStatus fileStatus =
		fileInfo->GetTotalArticles() == fileInfo->GetSuccessArticles() ? CompletedFile::cfSuccess :
		fileInfo->GetTotalArticles() == fileInfo->GetMissedArticles() + fileInfo->GetFailedArticles() ? CompletedFile::cfFailure :
		fileInfo->GetSuccessArticles() > 0 || fileInfo->GetFailedArticles() > 0 ? CompletedFile::cfPartial :
		CompletedFile::cfNone;

	if (g_Options->GetServerMode())
	{
		g_DiskState->DiscardFile(fileInfo->GetId(),
								 fileStatus == CompletedFile::cfSuccess || (fileDeleted && !keptForRetry), true, false);
		if (fileStatus == CompletedFile::cfPartial && (completed || keptForRetry))
		{
			g_DiskState->SaveFileState(fileInfo, true);
		}
	}

	// A kept file's saved state refers to the data already written, so that data stays too.
	if (!completed && !keptForRetry)
	{
		DiscardTempFiles(fileInfo);
	}

	if (completed || keptForRetry)
	{
		const std::string& outputFilename = fileInfo->GetOutputFilename();
		std::string filename = (completed && !outputFilename.empty())
			? fileInfo->GetNzbInfo()->CompletedFileName(outputFilename.c_str())
			: (fileInfo->GetFilename() ? fileInfo->GetFilename() : "");

		fileInfo->GetNzbInfo()->GetCompletedFiles()->emplace_back(
			fileInfo->GetId(),
			std::move(filename),
			fileInfo->GetOrigname() ? fileInfo->GetOrigname() : "", 
			fileStatus,
			fileStatus == CompletedFile::cfSuccess ? fileInfo->GetCrc() : 0,
			fileInfo->GetParFile(), 
			fileInfo->GetHash16k() ? fileInfo->GetHash16k() : "", 
			fileInfo->GetParSetId() ? fileInfo->GetParSetId() : ""
		);
	}

	if (completed && !fileDeleted)
	{
		ReplaceMissingPar(downloadQueue, nzbInfo, fileInfo);
	}

	if (g_Options->GetDirectRename())
	{
		m_directRenamer.FileDownloaded(downloadQueue, fileInfo);
	}

	DiscardDirectRenameIfDownloaded(nzbInfo);

	std::unique_ptr<FileInfo> srcFileInfo = nzbInfo->GetFileList()->Remove(fileInfo);

	DownloadQueue::Aspect aspect = { completed && !fileDeleted ?
		DownloadQueue::eaFileCompleted : DownloadQueue::eaFileDeleted,
		downloadQueue, nzbInfo, fileInfo };
	downloadQueue->Notify(&aspect);

	// now can destroy FileInfo
	srcFileInfo.reset();
}

void QueueCoordinator::DiscardTempFiles(FileInfo* fileInfo)
{
	m_openFiles.Close(fileInfo->GetId());
	if (!g_Options->GetDirectWrite() && !fileInfo->GetForceDirectWrite())
	{
		for (ArticleInfo* pa : fileInfo->GetArticles())
		{
			if (pa->GetResultFilename())
			{
				FileSystem::DeleteFile(pa->GetResultFilename());
			}
		}
	}

	const std::string& outputFilename = fileInfo->GetOutputFilename();
	if (g_Options->GetDirectWrite() && !outputFilename.empty() && !fileInfo->GetForceDirectWrite())
	{
		FileSystem::DeleteFile(outputFilename.c_str());
		if (fileInfo->IsHardLinked())
		{
			FileSystem::DeleteFile(fileInfo->GetHardLinkPath().c_str());
		}
	}
}

// The other repair files are paused and only loaded if a check asks for them. But without any par2-file on disk there is
// neither a check nor a rename. Each one of them describes all files, so the smallest takes the place of the missing one.
void QueueCoordinator::ReplaceMissingPar(DownloadQueue* downloadQueue, NzbInfo* nzbInfo, FileInfo* failedFile)
{
	if (!failedFile->GetParFile() || failedFile->GetSuccessArticles() > 0 || nzbInfo->GetDeleting() || nzbInfo->GetParking())
	{
		return;
	}

	for (CompletedFile& completedFile : *nzbInfo->GetCompletedFiles())
	{
		if (completedFile.GetStatus() != CompletedFile::cfFailure &&
			ParParser::SameParCollection(completedFile.GetFilename(), failedFile->GetFilename(), false))
		{
			return;
		}
	}

	FileInfo* smallest = nullptr;
	bool hasData = false;
	bool dataActive = false;
	for (FileInfo* fileInfo : nzbInfo->GetFileList())
	{
		if (fileInfo == failedFile || fileInfo->GetDeleted())
		{
			continue;
		}
		if (!fileInfo->GetParFile())
		{
			hasData = true;
			dataActive |= !fileInfo->GetPaused();
		}
		else if (ParParser::SameParCollection(fileInfo->GetFilename(), failedFile->GetFilename(), false))
		{
			if (!fileInfo->GetPaused())
			{
				return;
			}
			if (!smallest || fileInfo->GetSize() < smallest->GetSize())
			{
				smallest = fileInfo;
			}
		}
	}
	// If all other files are paused too, the user has paused the download.
	if (!smallest || (hasData && !dataActive))
	{
		return;
	}

	nzbInfo->PrintMessage(Message::mkInfo, "Unpausing %s%c%s, because %s is missing", nzbInfo->GetName(), PATH_SEPARATOR,
		smallest->GetFilename(), failedFile->GetFilename());
	smallest->SetPaused(false);
	smallest->SetExtraPriority(true);
	nzbInfo->SetChanged(true);
	WithdrawWaitingArticles(downloadQueue);
}

void QueueCoordinator::SaveQueueIfChanged()
{
	if (!g_Options->GetServerMode())
	{
		return;
	}

	GuardedDownloadQueue downloadQueue = DownloadQueue::Guard();
	bool hasChanges = m_downloadQueue.m_historyChanged;
	for (NzbInfo* nzbInfo : downloadQueue->GetQueue())
	{
		hasChanges |= nzbInfo->GetChanged();
	}

	if (hasChanges)
	{
		downloadQueue->Save();
	}
}

void QueueCoordinator::SaveAllPartialState(bool commitProgress)
{
	if (!g_Options->GetServerMode() || !g_Options->GetContinuePartial())
	{
		return;
	}

	GuardedDownloadQueue downloadQueue = DownloadQueue::Guard();
	for (NzbInfo* nzbInfo : downloadQueue->GetQueue())
	{
		for (FileInfo* fileInfo : nzbInfo->GetFileList())
		{
			SavePartialState(fileInfo);
		}
	}

	if (commitProgress)
	{
		downloadQueue->SaveChanged();
	}
	else
	{
		m_downloadQueue.m_stateChanged = true;
	}
}

void QueueCoordinator::SavePartialState(FileInfo* fileInfo)
{
	if (fileInfo->GetPartialChanged())
	{
		debug("Saving partial state for %s", fileInfo->GetFilename());
		if (fileInfo->GetPartialState() == FileInfo::psCompleted)
		{
			g_DiskState->DiscardFile(fileInfo->GetId(), false, false, true);
		}
		g_DiskState->SaveFileState(fileInfo, false);
		fileInfo->SetPartialChanged(false);
		fileInfo->SetPartialState(FileInfo::psPartial);
	}
}

void QueueCoordinator::LoadPartialState(FileInfo* fileInfo)
{
	if (fileInfo->GetPartialState() == FileInfo::psPartial)
	{
		g_DiskState->LoadFileState(fileInfo, g_ServerPool->GetServers(), false);
	}
	else if (fileInfo->GetPartialState() == FileInfo::psCompleted)
	{
		g_DiskState->LoadFileState(fileInfo, g_ServerPool->GetServers(), true);

		BString<1024> outputFilename("%s%c%s", fileInfo->GetNzbInfo()->GetDestDir(), PATH_SEPARATOR, fileInfo->GetFilename());
		fileInfo->SetOutputFilename(outputFilename);

		fileInfo->SetOutputInitialized(true);
		fileInfo->SetForceDirectWrite(true);
		fileInfo->SetFilenameConfirmed(true);
	}
}

void QueueCoordinator::SaveAllFileState()
{
	if (g_Options->GetServerMode() && m_downloadQueue.m_stateChanged)
	{
		GuardedDownloadQueue downloadQueue = DownloadQueue::Guard();
		g_DiskState->SaveAllFileInfos(downloadQueue);
	}
}

void QueueCoordinator::CheckHealth(DownloadQueue* downloadQueue, FileInfo* fileInfo)
{
	if (g_Options->GetHealthCheck() == Options::hcNone ||
		fileInfo->GetNzbInfo()->GetHealthPaused() ||
		fileInfo->GetNzbInfo()->GetDeleteStatus() == NzbInfo::dsHealth ||
		fileInfo->GetNzbInfo()->CalcHealth() >= fileInfo->GetNzbInfo()->CalcCriticalHealth(true) ||
		(g_Options->GetParScan() == Options::psDupe && g_Options->GetHealthCheck() == Options::hcPark &&
		 fileInfo->GetNzbInfo()->GetSuccessArticles() * 100 / fileInfo->GetNzbInfo()->GetTotalArticles() > 10))
	{
		return;
	}

	if (g_Options->GetHealthCheck() == Options::hcPause)
	{
		warn("Pausing %s due to health %.1f%% below critical %.1f%%", fileInfo->GetNzbInfo()->GetName(),
			fileInfo->GetNzbInfo()->CalcHealth() / 10.0, fileInfo->GetNzbInfo()->CalcCriticalHealth(true) / 10.0);
		fileInfo->GetNzbInfo()->SetHealthPaused(true);
		downloadQueue->EditEntry(fileInfo->GetNzbInfo()->GetId(), DownloadQueue::eaGroupPause, nullptr);
	}
	else if (g_Options->GetHealthCheck() == Options::hcDelete ||
		g_Options->GetHealthCheck() == Options::hcPark)
	{
		fileInfo->GetNzbInfo()->PrintMessage(Message::mkWarning,
			"Cancelling download and deleting %s due to health %.1f%% below critical %.1f%%",
			fileInfo->GetNzbInfo()->GetName(), fileInfo->GetNzbInfo()->CalcHealth() / 10.0,
			fileInfo->GetNzbInfo()->CalcCriticalHealth(true) / 10.0);
		fileInfo->GetNzbInfo()->SetDeleteStatus(NzbInfo::dsHealth);
		downloadQueue->EditEntry(fileInfo->GetNzbInfo()->GetId(),
			g_Options->GetHealthCheck() == Options::hcPark ? DownloadQueue::eaGroupParkDelete : DownloadQueue::eaGroupDelete,
			nullptr);
	}
}

void QueueCoordinator::LogDebugInfo()
{
	GuardedDownloadQueue downloadQueue = DownloadQueue::Guard();

	info("   ---------- Queue");
	int64 remaining, remainingForced;
	downloadQueue->CalcRemainingSize(&remaining, &remainingForced);
	info("     Remaining: %.1f MB, Forced: %.1f MB", remaining / 1024.0 / 1024.0, remainingForced / 1024.0 / 1024.0);
	info("     Download: %s, Post-process: %s, Scan: %s",
		 (g_WorkState->GetPauseDownload() ? "paused" : g_WorkState->GetTempPauseDownload() ? "temp-paused" : "active"),
		 (g_WorkState->GetPausePostProcess() ? "paused" : "active"),
		 (g_WorkState->GetPauseScan() ? "paused" : "active"));

	info("   ---------- QueueCoordinator");
	info("    Articles in progress: %i", (int)m_outstanding.size());
}

// Hands the pauses and the held files to the network component. Caller holds the queue lock.
void QueueCoordinator::PublishAdmission(DownloadQueue* downloadQueue)
{
	network::nntp::Admission admission{g_WorkState->GetPauseDownload() || g_WorkState->GetQuotaReached(),
		g_WorkState->GetTempPauseDownload(), {}};
	for (NzbInfo* nzbInfo : downloadQueue->GetQueue())
	{
		for (FileInfo* fileInfo : nzbInfo->GetFileList())
		{
			if (fileInfo->GetPaused())
			{
				admission.heldFiles.push_back(fileInfo->GetId());
			}
		}
	}
	m_nntp.SetAdmission(std::move(admission));
}

// Called under the queue lock after an edit or an added NZB. The leader is the file the pump serves next. Articles of
// the files served after it were submitted under the old order: they go back to the queue and the pump chooses them
// again. The leader's articles and those ahead of it keep their place, so the network queue stays full.
void QueueCoordinator::WithdrawWaitingArticles(DownloadQueue* downloadQueue)
{
	PublishAdmission(downloadQueue);
	const time_t curDate = Util::CurrentTime();
	const bool globalPause = g_WorkState->GetPauseDownload() || g_WorkState->GetQuotaReached();

	// The leader is the file the pump serves next: the scan's pick, skipping files without a waiting article.
	const uint64_t pass = ++m_scanPass;
	FileInfo* leader = nullptr;
	FileInfo* propagationWait = nullptr;
	FileInfo* busyFile = nullptr;
	for (FileInfo* candidate = PickNextFile(downloadQueue, pass, curDate, propagationWait, busyFile); candidate;
		 candidate = PickNextFile(downloadQueue, pass, curDate, propagationWait, busyFile))
	{
		if (HasWaitingArticle(candidate))
		{
			leader = candidate;
			break;
		}
		candidate->SetExhaustedPass(pass);
	}
	// Within one NZB the waiting file leads (tail fill). A forced NZB with downloads in flight that outranks it leads instead,
	// and then withdraws only the NZBs it outranks: its own files keep their batches.
	const bool busyLeads = busyFile && (!leader || NzbOutranks(busyFile->GetNzbInfo(), leader->GetNzbInfo()));
	if (busyLeads)
	{
		leader = busyFile;
	}

	// the position is needed only to rank the other files against a leader
	size_t leaderPosition = 0;
	if (leader)
	{
		size_t position = 0;
		for (NzbInfo* nzbInfo : downloadQueue->GetQueue())
		{
			for (FileInfo* fileInfo : nzbInfo->GetFileList())
			{
				if (fileInfo == leader)
				{
					leaderPosition = position;
				}
				position++;
			}
		}
	}
	const ScanRank leaderRank{leader, leaderPosition};

	// Under a temporary pause the pump starts only forced or ExtraPriority articles: withdrawing would free no slot for
	// a leader without them.
	const bool pumpStarts = leader && (!g_WorkState->GetTempPauseDownload() || RunsDuringTempPause(leader));

	std::vector<int64_t> withdrawnFiles;
	std::vector<int64_t> canceledFiles;
	size_t position = 0;
	for (NzbInfo* nzbInfo : downloadQueue->GetQueue())
	{
		// The leader's NZB serves its pending first articles ahead of the leader: none of its articles is withdrawn.
		const bool firstArticlesFirst = leader && nzbInfo == leader->GetNzbInfo() && FirstArticlesPending(nzbInfo);
		for (FileInfo* fileInfo : nzbInfo->GetFileList())
		{
			const ScanRank rank{fileInfo, position++};
			const bool servedAfterLeader = pumpStarts && !firstArticlesFirst &&
				(busyLeads ? NzbOutranks(leader->GetNzbInfo(), nzbInfo) : ServedBefore(leaderRank, rank));
			// A global pause holds everything but forced NZBs; a temporary pause holds everything but forced and
			// ExtraPriority files.
			const bool heldByPause = (globalPause && !nzbInfo->GetForcePriority()) ||
									 (g_WorkState->GetTempPauseDownload() && !RunsDuringTempPause(fileInfo));
			if (fileInfo->GetActiveDownloads() > 0 && (fileInfo->GetPaused() || heldByPause))
			{
				canceledFiles.push_back(fileInfo->GetId());
			}
			else if (fileInfo->GetActiveDownloads() > 0 && servedAfterLeader)
			{
				withdrawnFiles.push_back(fileInfo->GetId());
			}
		}
	}
	// A pause stops running batches; a reorder only returns waiting jobs, so connections keep their sessions and depth.
	m_nntp.CancelFiles(canceledFiles);
	m_nntp.WithdrawFiles(withdrawnFiles);

	debug("Withdrawal: %zu file(s) withdrawn, %zu canceled, leader %s, pump %s", withdrawnFiles.size(),
		  canceledFiles.size(), leader ? "found" : "none", pumpStarts ? "starts an article" : "does not start");
	if (!withdrawnFiles.empty() || !canceledFiles.empty())
	{
		if (leader)
		{
			leader->GetNzbInfo()->PrintMessage(
				Message::mkDetail,
				"Stopped downloads of %i file(s) and withdrew %i queued file(s) so %s%c%s is served first",
				(int)canceledFiles.size(), (int)withdrawnFiles.size(), leader->GetNzbInfo()->GetName(), PATH_SEPARATOR,
				leader->GetFilename());
		}
	}
	WakeUp();
}

/*
 * Returns True if the file was downloading, so its deletion is scheduled until the cancel completes.
 * Returns False if the file was deleted now. Either way the entry is deleted.
 */
bool QueueCoordinator::DeleteQueueEntry(DownloadQueue* downloadQueue, FileInfo* fileInfo)
{
	fileInfo->SetDeleted(true);
	bool downloading = fileInfo->GetActiveDownloads() > 0;
	if (downloading)
	{
		m_nntp.CancelFile(fileInfo->GetId());
	}

	if (!downloading)
	{
		DeleteFileInfo(downloadQueue, fileInfo, false);
	}
	return downloading;
}

bool QueueCoordinator::SetQueueEntryCategory(NzbInfo* nzbInfo, const char* category)
{
	if (nzbInfo->GetPostInfo())
	{
		error("Could not change category for %s. File in post-process-stage", nzbInfo->GetName());
		return false;
	}

	BString<1024> oldDestDir = nzbInfo->GetDestDir();

	nzbInfo->SetCategory(category);
	nzbInfo->BuildDestDirName();

	bool dirUnchanged = !strcmp(nzbInfo->GetDestDir(), oldDestDir);
	bool ok = dirUnchanged || FileCompletion::MoveCompletedFiles(nzbInfo, oldDestDir);

	return ok;
}

bool QueueCoordinator::SetQueueEntryName(NzbInfo* nzbInfo, const char* name)
{
	if (nzbInfo->GetPostInfo())
	{
		error("Could not rename %s. File in post-process-stage", nzbInfo->GetName());
		return false;
	}

	if (Util::EmptyStr(name))
	{
		error("Could not rename %s. The new name cannot be empty", nzbInfo->GetName());
		return false;
	}

	nzbInfo->SetName(NzbInfo::MakeNiceNzbName(name, false));

	if (nzbInfo->GetKind() == NzbInfo::nkUrl)
	{
		nzbInfo->SetFilename(BString<1024>("%s.nzb", nzbInfo->GetName()));
		return true;
	}

	BString<1024> oldDestDir = nzbInfo->GetDestDir();

	nzbInfo->BuildDestDirName();

	bool dirUnchanged = !strcmp(nzbInfo->GetDestDir(), oldDestDir);
	bool ok = dirUnchanged || FileCompletion::MoveCompletedFiles(nzbInfo, oldDestDir);

	return ok;
}

bool QueueCoordinator::MergeQueueEntries(DownloadQueue* downloadQueue, NzbInfo* destNzbInfo, NzbInfo* srcNzbInfo)
{
	if (destNzbInfo->GetPostInfo() || srcNzbInfo->GetPostInfo())
	{
		error("Could not merge %s and %s. File in post-process-stage", destNzbInfo->GetName(), srcNzbInfo->GetName());
		return false;
	}

	if (destNzbInfo->GetKind() == NzbInfo::nkUrl || srcNzbInfo->GetKind() == NzbInfo::nkUrl)
	{
		error("Could not merge %s and %s. URLs cannot be merged", destNzbInfo->GetName(), srcNzbInfo->GetName());
		return false;
	}

	// set new dest directory, new category and move downloaded files to new dest directory
	srcNzbInfo->SetFilename(srcNzbInfo->GetFilename());
	SetQueueEntryCategory(srcNzbInfo, destNzbInfo->GetCategory());

	// reattach file items to new NZBInfo-object
	for (std::unique_ptr<FileInfo>& fileInfo : *srcNzbInfo->GetFileList())
	{
		fileInfo->SetNzbInfo(destNzbInfo);
		destNzbInfo->GetFileList()->Add(std::move(fileInfo));
	}
	srcNzbInfo->GetFileList()->clear();

	destNzbInfo->SetFileCount(destNzbInfo->GetFileCount() + srcNzbInfo->GetFileCount());
	destNzbInfo->SetActiveDownloads(destNzbInfo->GetActiveDownloads() + srcNzbInfo->GetActiveDownloads());
	destNzbInfo->SetFullContentHash(0);
	destNzbInfo->SetFilteredContentHash(0);

	destNzbInfo->SetSize(destNzbInfo->GetSize() + srcNzbInfo->GetSize());
	destNzbInfo->SetRemainingSize(destNzbInfo->GetRemainingSize() + srcNzbInfo->GetRemainingSize());
	destNzbInfo->SetPausedFileCount(destNzbInfo->GetPausedFileCount() + srcNzbInfo->GetPausedFileCount());
	destNzbInfo->SetPausedSize(destNzbInfo->GetPausedSize() + srcNzbInfo->GetPausedSize());

	destNzbInfo->SetSuccessSize(destNzbInfo->GetSuccessSize() + srcNzbInfo->GetSuccessSize());
	destNzbInfo->SetCurrentSuccessSize(destNzbInfo->GetCurrentSuccessSize() + srcNzbInfo->GetCurrentSuccessSize());
	destNzbInfo->SetFailedSize(destNzbInfo->GetFailedSize() + srcNzbInfo->GetFailedSize());
	destNzbInfo->SetCurrentFailedSize(destNzbInfo->GetCurrentFailedSize() + srcNzbInfo->GetCurrentFailedSize());

	destNzbInfo->SetParSize(destNzbInfo->GetParSize() + srcNzbInfo->GetParSize());
	destNzbInfo->SetParSuccessSize(destNzbInfo->GetParSuccessSize() + srcNzbInfo->GetParSuccessSize());
	destNzbInfo->SetParCurrentSuccessSize(destNzbInfo->GetParCurrentSuccessSize() + srcNzbInfo->GetParCurrentSuccessSize());
	destNzbInfo->SetParFailedSize(destNzbInfo->GetParFailedSize() + srcNzbInfo->GetParFailedSize());
	destNzbInfo->SetParCurrentFailedSize(destNzbInfo->GetParCurrentFailedSize() + srcNzbInfo->GetParCurrentFailedSize());
	destNzbInfo->SetRemainingParCount(destNzbInfo->GetRemainingParCount() + srcNzbInfo->GetRemainingParCount());

	destNzbInfo->SetTotalArticles(destNzbInfo->GetTotalArticles() + srcNzbInfo->GetTotalArticles());
	destNzbInfo->SetSuccessArticles(destNzbInfo->GetSuccessArticles() + srcNzbInfo->GetSuccessArticles());
	destNzbInfo->SetFailedArticles(destNzbInfo->GetFailedArticles() + srcNzbInfo->GetFailedArticles());
	destNzbInfo->SetCurrentSuccessArticles(destNzbInfo->GetCurrentSuccessArticles() + srcNzbInfo->GetCurrentSuccessArticles());
	destNzbInfo->SetCurrentFailedArticles(destNzbInfo->GetCurrentFailedArticles() + srcNzbInfo->GetCurrentFailedArticles());
	destNzbInfo->GetServerStats()->ListOp(srcNzbInfo->GetServerStats(), ServerStatList::soAdd);
	destNzbInfo->GetCurrentServerStats()->ListOp(srcNzbInfo->GetCurrentServerStats(), ServerStatList::soAdd);

	destNzbInfo->SetMinTime(srcNzbInfo->GetMinTime() < destNzbInfo->GetMinTime() ? srcNzbInfo->GetMinTime() : destNzbInfo->GetMinTime());
	destNzbInfo->SetMaxTime(srcNzbInfo->GetMaxTime() > destNzbInfo->GetMaxTime() ? srcNzbInfo->GetMaxTime() : destNzbInfo->GetMaxTime());

	destNzbInfo->SetDownloadedSize(destNzbInfo->GetDownloadedSize() + srcNzbInfo->GetDownloadedSize());
	destNzbInfo->SetDownloadSec(destNzbInfo->GetDownloadSec() + srcNzbInfo->GetDownloadSec());
	destNzbInfo->SetDownloadStartTime((destNzbInfo->GetDownloadStartTime() > 0 &&
		destNzbInfo->GetDownloadStartTime() < srcNzbInfo->GetDownloadStartTime()) || srcNzbInfo->GetDownloadStartTime() == 0 ?
		destNzbInfo->GetDownloadStartTime() : srcNzbInfo->GetDownloadStartTime());

	// reattach completed file items to new NZBInfo-object
	for (CompletedFile& completedFile : srcNzbInfo->GetCompletedFiles())
	{
		destNzbInfo->GetCompletedFiles()->push_back(std::move(completedFile));
	}
	srcNzbInfo->GetCompletedFiles()->clear();

	// concatenate QueuedFilenames using character '|' as separator
	CString queuedFilename;
	queuedFilename.Format("%s|%s", destNzbInfo->GetQueuedFilename(), srcNzbInfo->GetQueuedFilename());
	destNzbInfo->SetQueuedFilename(queuedFilename);

	g_DiskState->DiscardFiles(srcNzbInfo);
	downloadQueue->GetQueue()->Remove(srcNzbInfo);

	return true;
}

/*
 * Creates new nzb-item out of existing files from other nzb-items.
 * If any of file-items is being downloaded the command fail.
 * For each file-item an event "eaFileDeleted" is fired.
 */
bool QueueCoordinator::SplitQueueEntries(DownloadQueue* downloadQueue, RawFileList* fileList, const char* name, NzbInfo** newNzbInfo)
{
	NzbInfo* srcNzbInfo = nullptr;

	for (FileInfo* fileInfo : fileList)
	{
		if (fileInfo->GetActiveDownloads() > 0 || fileInfo->GetCompletedArticles() > 0)
		{
			error("Could not split %s. File is already (partially) downloaded", fileInfo->GetFilename());
			return false;
		}
		if (fileInfo->GetNzbInfo()->GetPostInfo())
		{
			error("Could not split %s. File in post-process-stage", fileInfo->GetFilename());
			return false;
		}
		if (!srcNzbInfo)
		{
			srcNzbInfo = fileInfo->GetNzbInfo();
		}
	}

	if (!srcNzbInfo)
	{
		return false;
	}

	std::unique_ptr<NzbInfo> nzbInfo = std::make_unique<NzbInfo>();

	nzbInfo->SetFilename(srcNzbInfo->GetFilename());
	nzbInfo->SetName(name);
	nzbInfo->SetCategory(srcNzbInfo->GetCategory());
	nzbInfo->SetFullContentHash(0);
	nzbInfo->SetFilteredContentHash(0);
	nzbInfo->SetPriority(srcNzbInfo->GetPriority());
	nzbInfo->BuildDestDirName();
	nzbInfo->SetQueuedFilename(srcNzbInfo->GetQueuedFilename());
	nzbInfo->GetParameters()->CopyFrom(srcNzbInfo->GetParameters());

	srcNzbInfo->SetFullContentHash(0);
	srcNzbInfo->SetFilteredContentHash(0);

	for (FileInfo* fileInfo : fileList)
	{
		DownloadQueue::Aspect aspect = { DownloadQueue::eaFileDeleted, downloadQueue, fileInfo->GetNzbInfo(), fileInfo };
		downloadQueue->Notify(&aspect);

		nzbInfo->GetFileList()->Add(srcNzbInfo->GetFileList()->Remove(fileInfo));
		fileInfo->SetNzbInfo(nzbInfo.get());

		srcNzbInfo->SetFileCount(srcNzbInfo->GetFileCount() - 1);
		srcNzbInfo->SetSize(srcNzbInfo->GetSize() - fileInfo->GetSize());
		srcNzbInfo->SetRemainingSize(srcNzbInfo->GetRemainingSize() - fileInfo->GetRemainingSize());
		srcNzbInfo->SetCurrentSuccessSize(srcNzbInfo->GetCurrentSuccessSize() - fileInfo->GetSuccessSize());
		srcNzbInfo->SetCurrentFailedSize(srcNzbInfo->GetCurrentFailedSize() - fileInfo->GetFailedSize() - fileInfo->GetMissedSize());
		srcNzbInfo->SetTotalArticles(srcNzbInfo->GetTotalArticles() - fileInfo->GetTotalArticles());
		srcNzbInfo->SetFailedArticles(srcNzbInfo->GetFailedArticles() - fileInfo->GetMissedArticles());
		srcNzbInfo->SetCurrentSuccessArticles(srcNzbInfo->GetCurrentSuccessArticles() - fileInfo->GetSuccessArticles());
		srcNzbInfo->SetCurrentFailedArticles(srcNzbInfo->GetCurrentFailedArticles() - fileInfo->GetFailedArticles() - fileInfo->GetMissedArticles());
		srcNzbInfo->GetCurrentServerStats()->ListOp(fileInfo->GetServerStats(), ServerStatList::soSubtract);

		nzbInfo->SetFileCount(nzbInfo->GetFileCount() + 1);
		nzbInfo->SetSize(nzbInfo->GetSize() + fileInfo->GetSize());
		nzbInfo->SetRemainingSize(nzbInfo->GetRemainingSize() + fileInfo->GetRemainingSize());
		nzbInfo->SetCurrentSuccessSize(nzbInfo->GetCurrentSuccessSize() + fileInfo->GetSuccessSize());
		nzbInfo->SetCurrentFailedSize(nzbInfo->GetCurrentFailedSize() + fileInfo->GetFailedSize() + fileInfo->GetMissedSize());
		nzbInfo->SetTotalArticles(nzbInfo->GetTotalArticles() + fileInfo->GetTotalArticles());
		nzbInfo->SetFailedArticles(nzbInfo->GetFailedArticles() + fileInfo->GetMissedArticles());
		nzbInfo->SetCurrentSuccessArticles(nzbInfo->GetCurrentSuccessArticles() + fileInfo->GetSuccessArticles());
		nzbInfo->SetCurrentFailedArticles(nzbInfo->GetCurrentFailedArticles() + fileInfo->GetFailedArticles() + fileInfo->GetMissedArticles());
		nzbInfo->GetCurrentServerStats()->ListOp(fileInfo->GetServerStats(), ServerStatList::soAdd);

		if (fileInfo->GetParFile())
		{
			srcNzbInfo->SetParSize(srcNzbInfo->GetParSize() - fileInfo->GetSize());
			srcNzbInfo->SetParCurrentSuccessSize(srcNzbInfo->GetParCurrentSuccessSize() - fileInfo->GetSuccessSize());
			srcNzbInfo->SetParCurrentFailedSize(srcNzbInfo->GetParCurrentFailedSize() - fileInfo->GetFailedSize() - fileInfo->GetMissedSize());
			srcNzbInfo->SetRemainingParCount(srcNzbInfo->GetRemainingParCount() - 1);

			nzbInfo->SetParSize(nzbInfo->GetParSize() + fileInfo->GetSize());
			nzbInfo->SetParCurrentSuccessSize(nzbInfo->GetParCurrentSuccessSize() + fileInfo->GetSuccessSize());
			nzbInfo->SetParCurrentFailedSize(nzbInfo->GetParCurrentFailedSize() + fileInfo->GetFailedSize() + fileInfo->GetMissedSize());
			nzbInfo->SetRemainingParCount(nzbInfo->GetRemainingParCount() + 1);
		}

		if (fileInfo->GetPaused())
		{
			srcNzbInfo->SetPausedFileCount(srcNzbInfo->GetPausedFileCount() - 1);
			srcNzbInfo->SetPausedSize(srcNzbInfo->GetPausedSize() - fileInfo->GetRemainingSize());

			nzbInfo->SetPausedFileCount(srcNzbInfo->GetPausedFileCount() + 1);
			nzbInfo->SetPausedSize(nzbInfo->GetPausedSize() + fileInfo->GetRemainingSize());
		}
	}

	nzbInfo->UpdateMinMaxTime();
	if (srcNzbInfo->GetCompletedFiles()->empty())
	{
		srcNzbInfo->UpdateMinMaxTime();
	}

	if (srcNzbInfo->GetFileList()->empty())
	{
		g_DiskState->DiscardFiles(srcNzbInfo);
		downloadQueue->GetQueue()->Remove(srcNzbInfo);
	}

	*newNzbInfo = nzbInfo.get();
	downloadQueue->GetQueue()->Add(std::move(nzbInfo));

	return true;
}

void QueueCoordinator::DirectRenameCompleted(DownloadQueue* downloadQueue, NzbInfo* nzbInfo)
{
	for (FileInfo* fileInfo : nzbInfo->GetFileList())
	{
		if (g_Options->GetServerMode() && !fileInfo->GetArticles()->empty())
		{
			// save new file name into disk state file
			g_DiskState->SaveFile(fileInfo);
		}
	}

	DiscardDirectRename(nzbInfo);

	nzbInfo->SetDirectRenameStatus(NzbInfo::tsSuccess);

	if (g_Options->GetParCheck() != Options::pcForce)
	{
		downloadQueue->EditEntry(nzbInfo->GetId(), DownloadQueue::eaGroupResume, nullptr);
		downloadQueue->EditEntry(nzbInfo->GetId(), DownloadQueue::eaGroupPauseAllPars, nullptr);
	}

	if (g_Options->GetReorderFiles())
	{
		nzbInfo->PrintMessage(Message::mkInfo, "Reordering files for %s", nzbInfo->GetName());
		downloadQueue->EditEntry(nzbInfo->GetId(), DownloadQueue::eaGroupSortFiles, nullptr);
	}

	nzbInfo->SetChanged(true);
	downloadQueue->SaveChanged();

	DownloadQueue::Aspect namedAspect = { DownloadQueue::eaNzbNamed, downloadQueue, nzbInfo, nullptr };
	downloadQueue->Notify(&namedAspect);
}

void QueueCoordinator::DiscardDirectRename(NzbInfo* nzbInfo)
{
	int64 discardedSize = 0;
	int discardedCount = 0;

	for (FileInfo* fileInfo : nzbInfo->GetFileList())
	{
		if (fileInfo->GetParFile() && fileInfo->GetCompletedArticles() == 1 &&
			fileInfo->GetActiveDownloads() == 0)
		{
			bool locked = false;
			{
				Guard contentGuard = g_ArticleCache->GuardContent();
				locked = fileInfo->GetFlushLocked();
				if (!locked)
				{
					fileInfo->SetFlushLocked(true);
				}
			}

			if (!locked)
			{
				// discard downloaded articles from partially downloaded par-files
				discardedSize += fileInfo->GetSuccessSize();
				discardedCount++;

				DiscardDownloadedArticles(nzbInfo, fileInfo);
			}

			if (!locked)
			{
				Guard contentGuard = g_ArticleCache->GuardContent();
				fileInfo->SetFlushLocked(false);
			}
		}

		if (g_Options->GetServerMode() &&
			!fileInfo->GetArticles()->empty() && g_Options->GetContinuePartial() &&
			fileInfo->GetActiveDownloads() == 0 && fileInfo->GetCachedArticles() == 0)
		{
			// discard article infos to free up memory if possible
			debug("Discarding article infos for %s/%s", nzbInfo->GetName(), fileInfo->GetFilename());
			fileInfo->SetPartialChanged(true);
			SavePartialState(fileInfo);
			fileInfo->GetArticles()->clear();
		}
	}

	if (discardedSize > 0)
	{
		nzbInfo->PrintMessage(Message::mkDetail, "Discarded %s from %i files used for direct renaming",
			*Util::FormatSize(discardedSize), discardedCount);
	}
}

void QueueCoordinator::DiscardDownloadedArticles(NzbInfo* nzbInfo, FileInfo* fileInfo)
{
	// The written ranges describe articles that are no longer finished; a re-download must not see them as overlaps.
	m_articleLogs.erase(fileInfo->GetId());
	fileInfo->SetFirstUndefinedArticle(0);
	nzbInfo->SetRemainingSize(nzbInfo->GetRemainingSize() + fileInfo->GetSuccessSize() + fileInfo->GetFailedSize());
	if (fileInfo->GetPaused())
	{
		nzbInfo->SetPausedSize(nzbInfo->GetPausedSize() + fileInfo->GetSuccessSize() + fileInfo->GetFailedSize());
	}
	nzbInfo->GetCurrentServerStats()->ListOp(fileInfo->GetServerStats(), ServerStatList::soSubtract);
	fileInfo->GetServerStats()->clear();

	nzbInfo->SetCurrentSuccessArticles(nzbInfo->GetCurrentSuccessArticles() - fileInfo->GetSuccessArticles());
	nzbInfo->SetCurrentSuccessSize(nzbInfo->GetCurrentSuccessSize() - fileInfo->GetSuccessSize());
	nzbInfo->SetParCurrentSuccessSize(nzbInfo->GetParCurrentSuccessSize() - fileInfo->GetSuccessSize());
	fileInfo->SetSuccessSize(0);
	fileInfo->SetSuccessArticles(0);

	nzbInfo->SetCurrentFailedArticles(nzbInfo->GetCurrentFailedArticles() - fileInfo->GetFailedArticles());
	nzbInfo->SetCurrentFailedSize(nzbInfo->GetCurrentFailedSize() - fileInfo->GetFailedSize());
	nzbInfo->SetParCurrentFailedSize(nzbInfo->GetParCurrentFailedSize() - fileInfo->GetFailedSize());
	fileInfo->SetFailedSize(0);
	fileInfo->SetFailedArticles(0);

	fileInfo->SetCompletedArticles(0);
	fileInfo->SetRemainingSize(fileInfo->GetSize() - fileInfo->GetMissedSize());

	// discard temporary files
	DiscardTempFiles(fileInfo);
	g_DiskState->DiscardFile(fileInfo->GetId(), false, true, false);

	fileInfo->SetOutputFilename(nullptr);
	fileInfo->SetOutputInitialized(false);
	fileInfo->SetCachedArticles(0);
	fileInfo->SetPartialChanged(false);
	fileInfo->SetPartialState(FileInfo::psNone);

	if (g_Options->GetServerMode())
	{
		// free up memory used by articles if possible
		fileInfo->GetArticles()->clear();
	}
	else
	{
		// reset article states if discarding isn't possible
		for (ArticleInfo* articleInfo : fileInfo->GetArticles())
		{
			articleInfo->SetStatus(ArticleInfo::aiUndefined);
			articleInfo->SetResultFilename(nullptr);
			articleInfo->DiscardSegment();
		}
	}
}
