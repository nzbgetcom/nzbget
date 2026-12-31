/*
 *  This file is part of nzbget. See <https://nzbget.com>.
 *
 *  Copyright (C) 2004 Sven Henkel <sidddy@users.sourceforge.net>
 *  Copyright (C) 2007-2019 Andrey Prygunkov <hugbug@users.sourceforge.net>
 *  Copyright (C) 2024-2025 Denis <denis@nzbget.com>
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


#ifndef QUEUECOORDINATOR_H
#define QUEUECOORDINATOR_H

#include <atomic>
#include <functional>
#include <memory>

#include "ArticleService.h"
#include "Async.h"
#include "DirectRenamer.h"
#include "DownloadInfo.h"
#include "Log.h"
#include "NzbFile.h"
#include "Observer.h"
#include "OpenFiles.h"
#include "ProgressCommitGate.h"
#include "QueueEditor.h"
#include "WorkerService.h"
#include <unordered_map>

class ArticleWriter;
class CompletionJob;
class FileCompletion;
struct CompletionResult;

class QueueCoordinatorTest;

/// Plans the downloads of the queue. A component: all its work runs as handlers on the control executor
/// given at construction. Stop() cancels the articles in flight, waits for their results and saves the queue.
class QueueCoordinator : public async::Component, public Observer, public Debuggable
{
public:
	/// Construction only wires the component; the global state it loads from is set up after the constructor.
	QueueCoordinator(async::Executor control, network::nntp::ArticleService& articles, async::WorkerService& worker,
					 disk::OpenFiles& openFiles);
	~QueueCoordinator() override;
	/// Loads the queue, applies the WorkState and starts planning downloads. Called once, after Init().
	void Start();
	void Stop() noexcept override;
	bool IsStopped() const noexcept { return m_stopping; }
	void Update(Subject* caller, void* aspect) override;

	// editing queue
	NzbInfo* AddNzbFileToQueue(std::unique_ptr<NzbInfo> nzbInfo, NzbInfo* urlInfo, bool addFirst);
	void CheckDupeFileInfos(NzbInfo* nzbInfo);
	// Caller holds the queue guard. Drops the written ranges of articles that were reset and must download again.
	void ForgetArticleLog(int64_t fileId) { m_articleLogs.erase(fileId); }
	bool HasMoreJobs() const { return m_hasMoreJobs; }
	void DiscardTempFiles(FileInfo* fileInfo);
	/// Removes what is already loaded of the paused files of a finished download, from the article cache and from disk.
	/// The caller holds the queue guard. If such a file is needed later, it is loaded again from the beginning.
	void DiscardPausedFiles(NzbInfo* nzbInfo);
	bool DeleteQueueEntry(DownloadQueue* downloadQueue, FileInfo* fileInfo);
	/// Caller holds the queue guard: the leader is chosen and the queue read under it.
	void WithdrawWaitingArticles(DownloadQueue* downloadQueue);
	// Hands the files held by a pause to the network component; caller holds the queue lock.
	void PublishAdmission(DownloadQueue* downloadQueue);
	bool SetQueueEntryCategory(NzbInfo* nzbInfo, const char* category);
	bool SetQueueEntryName(NzbInfo* nzbInfo, const char* name);
	bool MergeQueueEntries(DownloadQueue* downloadQueue, NzbInfo* destNzbInfo, NzbInfo* srcNzbInfo);
	bool SplitQueueEntries(DownloadQueue* downloadQueue, RawFileList* fileList, const char* name, NzbInfo** newNzbInfo);

	// files posted less than propagationDelay seconds ago are held back from downloading
	static bool IsPropagationWait(time_t postTime, int propagationDelay, time_t curDate);

protected:
	void LogDebugInfo() override;

private:
	class CoordinatorDownloadQueue : public DownloadQueue
	{
	public:
		CoordinatorDownloadQueue(QueueCoordinator* owner) : m_owner(owner) {}
		bool EditEntry(int ID, EEditAction action, const char* args) override;
		bool EditList(IdList* idList, NameList* nameList, EMatchMode matchMode,
			EEditAction action, const char* args) override;
		void HistoryChanged() override { m_historyChanged = true; }
		void Save() override;
		void SaveChanged() override;
	private:
		QueueCoordinator* m_owner;
		bool m_massEdit = false;
		bool m_wantSave = false;
		bool m_historyChanged = false;
		bool m_stateChanged = false;
		friend class QueueCoordinator;
	};

	class CoordinatorDirectRenamer : public DirectRenamer
	{
	public:
		CoordinatorDirectRenamer(QueueCoordinator* owner, disk::OpenFiles& openFiles) : DirectRenamer(openFiles), m_owner(owner) {}
	protected:
		void RenameCompleted(DownloadQueue* downloadQueue, NzbInfo* nzbInfo) override
			{ m_owner->DirectRenameCompleted(downloadQueue, nzbInfo); }
		void PauseChanged(DownloadQueue* downloadQueue) override { m_owner->WithdrawWaitingArticles(downloadQueue); }
	private:
		QueueCoordinator* m_owner;
	};

	// article jobs in flight, keyed by NntpComponent token; guarded by DownloadQueue::Guard
	struct OutstandingArticle
	{
		FileInfo* fileInfo;
		ArticleInfo* articleInfo;
		int articleIndex;
		std::shared_ptr<ArticleWriter> writer;
		std::shared_ptr<ArticleContentAnalyzer> analyzer;
	};

	// Per-file written ranges and the NZB size bound, keyed by file id.
	struct ArticleLog
	{
		std::shared_ptr<network::nntp::WrittenRanges> written;
		int64_t maxFileSize{0};
	};
	ArticleLog& GetArticleLog(FileInfo* fileInfo);

	CoordinatorDownloadQueue m_downloadQueue{this};
	std::unordered_map<uint64_t, OutstandingArticle> m_outstanding;
	std::unordered_map<int64_t, ArticleLog> m_articleLogs;
	uint64_t m_nextToken = 1;
	QueueEditor m_queueEditor;
	CoordinatorDirectRenamer m_directRenamer; // the init list passes the ctor parameter: m_openFiles is declared after this member
	std::atomic<bool> m_hasMoreJobs{true};
	std::atomic<bool> m_pumpPending{false}; // set by WakeUp while a pump is queued, cleared at the start of Pump
	std::atomic<bool> m_workStateChanged{false}; // set by Update(); the pump withdraws under the queue lock
	int m_pendingCompletions = 0; // executor only: completions whose disk steps run on a lane; the drain waits for them
	std::atomic<unsigned> m_leaderPauseState{0}; // the pause and quota inputs of the leader order, as Update saw them last
	int m_propagationWaitLoggedId = 0;
	uint64_t m_scanPass = 0; // guarded by the queue lock: one value per scan (GetNextArticle, withdrawal)
	network::nntp::ArticleService& m_nntp;
	async::WorkerService& m_worker;
	disk::OpenFiles& m_openFiles;
	async::Executor m_executor; // Pump, the tick and the drain run here, one at a time
	async::SteadyTimer m_tick{m_executor};
	async::WorkGate m_work; // counts the handlers posted to m_executor, and the progress commits on a lane
	ProgressCommitGate m_progressGate;
	std::atomic<bool> m_stopping{false};
	bool m_tickDisarmed{false}; // executor only: set by Stop() before the gate closes
	bool m_wasStandBy{true};	// executor only
	time_t m_lastReset{0};		// executor only: the once-per-second housekeeping
	std::mutex m_drainMutex;
	std::condition_variable m_drainCond;
	bool m_drained{false}; // guarded by m_drainMutex

	friend class QueueCoordinatorTest;

	bool GetNextArticle(DownloadQueue* downloadQueue, FileInfo*& fileInfo, ArticleInfo*& articleInfo,
						int& articleIndex);
	// busyFile: a file with downloads in flight, from the highest-ranked eligible forced NZB that has one.
	FileInfo* PickNextFile(DownloadQueue* downloadQueue, uint64_t pass, time_t curDate, FileInfo*& propagationWaitFile,
						   FileInfo*& busyFile);
	bool GetNextFirstArticle(NzbInfo* nzbInfo, FileInfo* &fileInfo, ArticleInfo* &articleInfo);
	bool StartArticleDownload(FileInfo* fileInfo, ArticleInfo* articleInfo, int articleIndex);
	void ProcessCompletions();
	void OnArticleResult(const network::nntp::ArticleResult& result);
	void DeleteDownloader(DownloadQueue* downloadQueue, FileInfo* fileInfo, bool fileCompleted);
	void DeleteFileInfo(DownloadQueue* downloadQueue, FileInfo* fileInfo, bool completed);
	void DirectRenameCompleted(DownloadQueue* downloadQueue, NzbInfo* nzbInfo);
	void DiscardDirectRename(NzbInfo* nzbInfo);
	void DiscardDirectRenameIfDownloaded(NzbInfo* nzbInfo);
	void DiscardDownloadedArticles(NzbInfo* nzbInfo, FileInfo* fileInfo);
	void CheckHealth(DownloadQueue* downloadQueue, FileInfo* fileInfo);
	void Load();
	void SaveQueueIfChanged();
	void SaveAllPartialState(bool commitProgress = true);
	void SavePartialState(FileInfo* fileInfo);
	void LoadPartialState(FileInfo* fileInfo);
	void SaveAllFileState();
	void Pump();
	void WakeUp();
	void CompleteFile(ArticleWriter& writer, FileInfo* fileInfo);
	// Stops downloading after the disk refused a write of nzbInfo.
	void PauseOnDiskError(DownloadQueue* downloadQueue, NzbInfo* nzbInfo);
	void FinishCompletion(FileCompletion& completion, FileInfo* fileInfo, const CompletionResult& result);
	async::Awaitable<void> CompleteFileOnWorker(std::shared_ptr<CompletionJob> job,
		std::shared_ptr<FileCompletion> completion, FileInfo* fileInfo, async::WorkGate::Ticket ticket,
		std::shared_ptr<std::atomic<bool>> pendingEnded);
	async::Awaitable<void> RunProgressCommitOnWorker(std::function<bool()> commit, async::WorkGate::Ticket ticket,
		std::shared_ptr<std::atomic<bool>> ended);
	void CommitProgress(DownloadQueue* downloadQueue);
	void EndProgressCommit();
	void ArmTick();
	void NotifyDrained();
	void WaitDrained();
	void CloseExecutor();
	void ApplyWorkState();
};

extern QueueCoordinator* g_QueueCoordinator;

namespace async
{

template <> struct ComponentTraits<QueueCoordinator>
{
	static constexpr ComponentId Id = ComponentId::Queue;
	static constexpr std::string_view Name = "queue";
};

} // namespace async

#endif
