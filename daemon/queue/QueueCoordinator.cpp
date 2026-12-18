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
#include "DiskComponent.h"
#include "DiskState.h"
#include "FileSystem.h"
#include "Options.h"
#include "Reply.h"
#include "ServerPool.h"
#include "StatMeter.h"
#include "Util.h"
#include "WorkState.h"
#include "nzbget.h"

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
		// the full save discards "progress" at its end; a progress commit still renaming would bring it back
		// shortcut: the wait runs under the guard and behind any slow op queued on the commit's lane; upgrade by
		// letting the full save mark itself pending and finish after the commit
		m_owner->m_progressGate.WaitIdle();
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

QueueCoordinator::QueueCoordinator(async::Executor control, network::nntp::NntpComponent& nntp,
								   disk::DiskComponent& disk)
	: m_directRenamer(this, disk.Files()), m_nntp(nntp), m_disk(disk), m_strand(boost::asio::make_strand(control)), m_tick(m_strand)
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
		CloseStrand();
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
// run, so a large queue cannot keep the strand busy.
constexpr int MAX_ARTICLE_STARTS_PER_PUMP = 16;

// Runs on m_strand. Starts up to MAX_ARTICLE_STARTS_PER_PUMP articles, collects the results and does the once-per-second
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
		bool canProceed = !m_stopping && m_nntp.Capacity() > 0;
		// without a free slot the scan is skipped; m_hasMoreJobs stays set through m_outstanding, and the next scan
		// runs when a result or the tick wakes the pump
		bool hasMoreArticles = (canProceed || m_outstanding.empty()) &&
			GetNextArticle(downloadQueue, fileInfo, articleInfo, articleIndex);

		started = false;
		if (hasMoreArticles && canProceed && (!g_WorkState->GetTempPauseDownload() || fileInfo->GetExtraPriority()))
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
		async::PostCounted(m_work, m_strand, [this] { Pump(); });
	}
}

// A failed close can lose buffered bytes, so it is logged where it happens; the destructor would drop it.
static void CloseOutputFile(const std::shared_ptr<disk::PositionalFile>& file)
{
	if (!file->Close())
	{
		error("Could not close output file: %s", *FileSystem::GetLastErrorMessage());
	}
}

// Runs on the strand or a disk lane. Closing may block (network filesystems, antivirus scan on close); the lane takes that
// while the queue keeps planning. A full or stopped lane refuses the op, which is destroyed unrun, so the strand
// keeps its own reference and closes the file here.
// shortcut: under full lanes the close stays on the strand, as before; a bounded wait would hold more open handles
void QueueCoordinator::ReleaseOutputFile(std::shared_ptr<disk::PositionalFile> file)
{
	if (!file)
	{
		return;
	}
	if (!m_disk.TrySend(m_disk.AssignLane(), [file] { CloseOutputFile(file); }))
	{
		CloseOutputFile(file);
	}
}

// No handler of the strand runs after this: the tick is disarmed, the gate waits for the handlers already queued,
// and the progress listener is removed so the component no longer calls into this object.
void QueueCoordinator::CloseStrand()
{
	boost::asio::dispatch(m_strand, boost::asio::use_future(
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
	for (network::nntp::ArticleResult& result : m_nntp.Completions().Drain())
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
			for (auto& entry : m_outstanding)
			{
				m_nntp.CancelFile(entry.second.fileInfo->GetId());
			}
		}
		debug("Article downloads are canceled");

		// the canceled results reach the pump, which reports the drain
		WakeUp();
		WaitDrained();

		CloseStrand();
		// The throttled save leaves up to SAVE_INTERVAL of counters unsaved, so the exit saves them first: a throw in
		// the queue saves below must not skip them.
		g_StatMeter->Save();
		SaveAllPartialState();
		SaveQueueIfChanged();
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

bool NzbOutranks(NzbInfo* nzbInfo, NzbInfo* other)
{
	return (nzbInfo->HasExtraPriority() == other->HasExtraPriority() && nzbInfo->GetPriority() > other->GetPriority()) ||
		nzbInfo->HasExtraPriority() > other->HasExtraPriority();
}

bool FileOutranks(FileInfo* fileInfo, FileInfo* other)
{
	return (fileInfo->GetExtraPriority() == other->GetExtraPriority() &&
				fileInfo->GetNzbInfo()->GetPriority() > other->GetNzbInfo()->GetPriority()) ||
		fileInfo->GetExtraPriority() > other->GetExtraPriority();
}

} // namespace

// The file the scan serves next, without moving any cursor. Files whose exhausted mark is this pass are skipped.
// busyFile: the first file with downloads in flight in the highest-ranked eligible NZB; the caller weighs it against the pick.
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
		if (nzbPaused || heldByGate)
		{
			continue;
		}
		bool outranksPick = !fileInfo || nzbHigherPriority;

		for (FileInfo* fileInfo1 : nzbInfo->GetFileList())
		{
			bool alreadyChecked = fileInfo1->GetExhaustedPass() == pass;

			bool propagationWait = IsPropagationWait(fileInfo1->GetTime(), g_Options->GetPropagationDelay(), curDate);

			bool startable = !fileInfo1->GetPaused() && !fileInfo1->GetDeleted() && !propagationWait;
			if (startable && fileInfo1->GetActiveDownloads() > 0 &&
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
		// A higher-ranked NZB with downloads in flight keeps the connections: the pick waits for it.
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

	auto writer = std::make_shared<ArticleWriter>(m_disk.Files());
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
	job.group = fileInfo->GetGroups()->empty() ? std::string() : std::string(fileInfo->GetGroups()->back());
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
	// Created on the control strand; every later job of the same article reuses it.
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
	return "server " + std::to_string(serverId);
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
		// Out of memory is not the article's fault: it goes back to the queue like a canceled one.
		bool retry = report.outcome == network::nntp::ArticleOutcome::Canceled ||
					 (report.outcome == network::nntp::ArticleOutcome::Failed &&
					  report.error == network::Error::ResourceExhausted);
		if (retry)
		{
			articleInfo->SetTriedServers(result.triedServers);
		}
		bool fileCompleted = false;
		const std::string articleName = ArticleLogName(nzbInfo, fileInfo, articleInfo);
		const std::string serverName = ServerNameOf(result.serverId);
		if (finished)
		{
			detail("Successfully downloaded %s @ %s", articleName.c_str(), serverName.c_str());
		}
		else if (retry && report.outcome == network::nntp::ArticleOutcome::Canceled)
		{
			debug("Download %s cancelled, will retry", articleName.c_str());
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

		if (finished)
		{
			// Recorded before the status, so the ranges already cover the article when it becomes finished.
			ArticleLog& log = GetArticleLog(fileInfo);
			log.written->Add(articleInfo->GetSegmentOffset(), articleInfo->GetSegmentSize());
			articleInfo->SetStatus(ArticleInfo::aiFinished);
			// Written outcome is reported after the article's lane ops settled, so no attempt can need the lane again.
			articleInfo->SetDiskLane(nullptr);
			articleInfo->SetTriedServers({});
			fileInfo->SetSuccessSize(fileInfo->GetSuccessSize() + articleInfo->GetSize());
			nzbInfo->SetCurrentSuccessSize(nzbInfo->GetCurrentSuccessSize() + articleInfo->GetSize());
			nzbInfo->SetParCurrentSuccessSize(nzbInfo->GetParCurrentSuccessSize() + (fileInfo->GetParFile() ? articleInfo->GetSize() : 0));
			fileInfo->SetSuccessArticles(fileInfo->GetSuccessArticles() + 1);
			nzbInfo->SetCurrentSuccessArticles(nzbInfo->GetCurrentSuccessArticles() + 1);
		}
		else if (!retry)
		{
			articleInfo->SetStatus(ArticleInfo::aiFailed);
			fileInfo->SetFailedSize(fileInfo->GetFailedSize() + articleInfo->GetSize());
			nzbInfo->SetCurrentFailedSize(nzbInfo->GetCurrentFailedSize() + articleInfo->GetSize());
			nzbInfo->SetParCurrentFailedSize(nzbInfo->GetParCurrentFailedSize() + (fileInfo->GetParFile() ? articleInfo->GetSize() : 0));
			fileInfo->SetFailedArticles(fileInfo->GetFailedArticles() + 1);
			nzbInfo->SetCurrentFailedArticles(nzbInfo->GetCurrentFailedArticles() + 1);
		}
		else
		{
			articleInfo->SetStatus(ArticleInfo::aiUndefined);
			// the article was started before the cursor, so the next scan must consider it again
			if (outstanding.articleIndex >= 0)
			{
				fileInfo->SetFirstUndefinedArticle(
					std::min(fileInfo->GetFirstUndefinedArticle(), outstanding.articleIndex));
			}
			if (articleInfo->GetPartNumber() == 1)
			{
				nzbInfo->SetAllFirst(false);
			}
		}

		if (!retry)
		{
			fileInfo->SetRemainingSize(fileInfo->GetRemainingSize() - articleInfo->GetSize());
			nzbInfo->SetRemainingSize(nzbInfo->GetRemainingSize() - articleInfo->GetSize());
			if (fileInfo->GetPaused())
			{
				nzbInfo->SetPausedSize(nzbInfo->GetPausedSize() - articleInfo->GetSize());
			}
			fileInfo->SetCompletedArticles(fileInfo->GetCompletedArticles() + 1);
			fileCompleted = (int)fileInfo->GetArticles()->size() == fileInfo->GetCompletedArticles();

			ServerStatList articleStats;
			articleStats.StatOp(result.serverId, finished ? 1 : 0, finished ? 0 : 1, ServerStatList::soSet);
			fileInfo->GetServerStats()->ListOp(&articleStats, ServerStatList::soAdd);
			nzbInfo->GetCurrentServerStats()->ListOp(&articleStats, ServerStatList::soAdd);
			fileInfo->SetPartialChanged(true);
		}

		if (result.serverId > 0)
		{
			ServerVolume::Stats stats;
			stats.bytes = static_cast<uint32>(report.bytes);
			stats.articles.success = finished ? 1 : 0;
			stats.articles.failed = (!finished && !retry) ? 1 : 0;
			g_StatMeter->AddServerStats(stats, result.serverId);
		}

		if (!fileInfo->GetFilenameConfirmed() && finished && !report.meta.name.empty())
		{
			// in "FileNaming=auto"-mode prefer filename from nzb-file to filename read from article
			// if the name from article seems to be obfuscated
			bool useFilenameFromArticle =
				g_Options->GetFileNaming() == Options::nfArticle ||
				(g_Options->GetFileNaming() == Options::nfAuto &&
				 !Deobfuscation::IsExcessivelyObfuscated(report.meta.name) && !nzbInfo->GetManyDupeFiles());
			if (useFilenameFromArticle)
			{
				fileInfo->SetFilename(report.meta.name.c_str());
				fileInfo->MakeValidFilename();
			}
			fileInfo->SetFilenameConfirmed(true);
			if (g_Options->GetDupeCheck() &&
				nzbInfo->GetDupeMode() != dmForce &&
				!nzbInfo->GetManyDupeFiles() &&
				FileSystem::FileExists(BString<1024>("%s%c%s", nzbInfo->GetDestDir(), PATH_SEPARATOR, fileInfo->GetFilename())))
			{
				warn("File \"%s\" seems to be duplicate, cancelling download and deleting file from queue", fileInfo->GetFilename());
				fileCompleted = false;
				fileInfo->SetDupeDeleted(true);
				DeleteQueueEntry(downloadQueue, fileInfo);
			}
		}

		if (analyzer && finished)
		{
			m_directRenamer.ArticleDownloaded(downloadQueue, fileInfo, articleInfo, analyzer.get());
		}

		nzbInfo->SetDownloadedSize(nzbInfo->GetDownloadedSize() + report.bytes);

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

// Runs on the strand. The disk steps run on a disk lane, so the strand keeps planning meanwhile; the result is applied
// back on the strand. The lane op holds a work ticket, so Stop waits for it, and the drain waits for the count of
// pending completions. A closed gate or a full lane runs the steps inline, as before.
// shortcut: with ArticleCache>0 the cache flush can revisit this file while the lane writes and spin until it ends;
// upgrade by letting CheckFlush skip files whose completion is in flight.
void QueueCoordinator::CompleteFile(ArticleWriter& writer, FileInfo* fileInfo)
{
	auto completion = std::make_shared<FileCompletion>(writer);
	auto job = std::make_shared<CompletionJob>(completion->Snapshot());
	auto finish = [this, completion, fileInfo](const CompletionResult& result)
	{
		completion->ApplyResult(result);
		fileInfo->SetPartialChanged(false);

		GuardedDownloadQueue downloadQueue = DownloadQueue::Guard();
		DeleteDownloader(downloadQueue, fileInfo, true);
	};
	OutputReleaser release = [this](std::shared_ptr<disk::PositionalFile> file) { ReleaseOutputFile(std::move(file)); };

	if (auto ticket = m_work.Enter())
	{
		// std::function needs a copyable capture, so the move-only ticket is shared.
		auto counted = std::make_shared<async::WorkGate::Ticket>(std::move(*ticket));
		if (m_disk.TrySend(m_disk.AssignLane(), [this, job, counted, release, finish]
			{
				CompletionResult result = job->RunDisk(m_disk.Files(), release);
				async::PostCounted(m_work, m_strand, [this, finish, result = std::move(result)]
				{
					--m_pendingCompletions;
					finish(result);
					WakeUp(); // the drain may be waiting for this completion
				});
			}))
		{
			// The tail runs on the strand, which is busy here, so the count is up before it can drop.
			++m_pendingCompletions;
			return;
		}
	}
	finish(job->RunDisk(m_disk.Files(), release));
}

// Called under the queue guard, from the strand or another thread. The progress bytes are built here, so they match
// the queue at this call; only the commit (fsync, rename) runs on a disk lane. The gate is taken before the build:
// the build may discard the progress file, which an in-flight rename would otherwise bring back.
void QueueCoordinator::CommitProgress(DownloadQueue* downloadQueue)
{
	if (!m_progressGate.TryBegin())
	{
		return; // the commit in flight repeats the save when it ends
	}

	// Every path that does not queue the commit must end the gate once, or later saves are refused for good.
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

	bool queued = false;
	try
	{
		queued = QueueProgressCommit(commit);
	}
	catch (...)
	{
		EndProgressCommit();
		throw;
	}
	if (!queued)
	{
		RunProgressCommit(commit);
	}
}

// The queued op ends the gate itself. A refused lane or a closed queue leaves the commit to the caller.
bool QueueCoordinator::QueueProgressCommit(const std::function<bool()>& commit)
{
	auto ticket = m_work.Enter();
	if (!ticket)
	{
		return false;
	}
	// std::function needs a copyable capture, so the move-only ticket is shared.
	auto counted = std::make_shared<async::WorkGate::Ticket>(std::move(*ticket));
	return m_disk.TrySend(m_disk.AssignLane(), [this, commit, counted] { RunProgressCommit(commit); });
}

void QueueCoordinator::RunProgressCommit(const std::function<bool()>& commit)
{
	try
	{
		commit();
	}
	catch (...)
	{
		EndProgressCommit();
		throw;
	}
	EndProgressCommit();
}

// A save requested during the commit is repeated on the strand from live state. Nothing is posted once the queue
// stops: the final saves in Stop cover what is left.
void QueueCoordinator::EndProgressCommit()
{
	if (m_progressGate.End())
	{
		async::PostCounted(m_work, m_strand, []
		{
			GuardedDownloadQueue downloadQueue = DownloadQueue::Guard();
			downloadQueue->SaveChanged();
		});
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
		ArticleWriter writer(m_disk.Files());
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
	m_disk.Files().Close(fileInfo->GetId());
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

void QueueCoordinator::SaveQueueIfChanged()
{
	if (!g_Options->GetServerMode())
	{
		return;
	}

	bool hasChanges = false;
	GuardedDownloadQueue downloadQueue = DownloadQueue::Guard();
	for (NzbInfo* nzbInfo : downloadQueue->GetQueue())
	{
		hasChanges |= nzbInfo->GetChanged();
	}

	if (hasChanges)
	{
		downloadQueue->Save();
	}
}

void QueueCoordinator::SaveAllPartialState()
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

	downloadQueue->SaveChanged();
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
	// Within one NZB the waiting file leads (tail fill). An NZB with downloads in flight that outranks it leads instead,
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

	// Under a temporary pause the pump starts only ExtraPriority articles: withdrawing would free no slot for a leader without it.
	const bool pumpStarts = leader && (!g_WorkState->GetTempPauseDownload() || leader->GetExtraPriority());

	std::vector<int64_t> withdrawnFiles;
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
			// A global pause holds everything but forced NZBs; a temporary pause holds everything but ExtraPriority
			// files.
			const bool heldByPause = (globalPause && !nzbInfo->GetForcePriority()) ||
									 (g_WorkState->GetTempPauseDownload() && !fileInfo->GetExtraPriority());
			if (fileInfo->GetActiveDownloads() > 0 && (fileInfo->GetPaused() || heldByPause || servedAfterLeader))
			{
				withdrawnFiles.push_back(fileInfo->GetId());
			}
		}
	}
	// Aborts the batches in flight too: a batch the server keeps answering would download beside the leader.
	m_nntp.CancelFiles(withdrawnFiles);

	debug("Withdrawal: %zu file(s) canceled, leader %s, pump %s", withdrawnFiles.size(), leader ? "found" : "none",
		   pumpStarts ? "starts an article" : "does not start");
	if (!withdrawnFiles.empty() && leader)
	{
		leader->GetNzbInfo()->PrintMessage(
			Message::mkDetail, "Stopped downloads of %i files held or behind so %s%c%s is served first",
			(int)withdrawnFiles.size(), leader->GetNzbInfo()->GetName(), PATH_SEPARATOR, leader->GetFilename());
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
