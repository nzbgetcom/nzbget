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

#ifndef NETWORK_NNTP_COMPONENT_H
#define NETWORK_NNTP_COMPONENT_H

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <mutex>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "Async.h"
#include "ArticleAttempt.h"
#include "ArticleClaimer.h"
#include "ArticleFetcher.h"
#include "ArticleOutput.h"
#include "ArticleQueue.h"
#include "ArticleSettle.h"
#include "ArticleSink.h"
#include "CompletionQueue.h"
#include "ConnectionSlot.h"
#include "IdlePool.h"
#include "LeaseRegistry.h"
#include "LeaseState.h"
#include "NntpDispatcher.h"
#include "NntpSlot.h"
#include "PipeliningPolicy.h"
#include "ServerChecker.h"
#include "ServerOutageLog.h"
#include "ServerSelect.h"
#include "ServerStatusLatency.h"
#include "SessionOpener.h"
#include "SessionStartSpacing.h"
#include "WrittenRanges.h"

namespace network::nntp
{

/// One configured server. view.id, level, group, optional and retention come from the config;
/// the component sets view.active and the free connection counts from maxConnections.
struct ServerConfig
{
	ServerView view;
	ServerCheck connect;
	int maxConnections{0};
	PipelineMode pipelining{PipelineMode::Auto};
};

struct NntpComponentConfig
{
	size_t submitCapacity{0};
	std::vector<ServerConfig> servers;
	SinkFactory sinkFactory; // required when servers are configured
	// ArticleRetries and RetryInterval reach the component through MakeNntpConfig; these defaults apply to tests only.
	int articleRetries{3};
	int64_t retryInterval{60}; // seconds a server stays blocked after a failed connect
	// A connection that has served no article for this long is closed; see Complete().
	std::chrono::milliseconds idleHold{std::chrono::seconds{30}};
	// An idle session older than this is probed with DATE before an article is handed to it; zero probes every reuse.
	std::chrono::seconds idleProbeAfter{60};
	// Network-time budget of each article (ArticleTimeout); zero means no budget. See FetchOptions::articleDeadline.
	std::chrono::milliseconds articleTimeout{60000};
	bool crcCheck{true};					 // see FetchOptions::crcCheck
	bool rawArticle{false};					 // fetch ARTICLE instead of BODY and store the article as it arrives
	std::function<void(size_t)> onBodyBytes; // see FetchOptions::onBodyBytes
};

// The sooner of two wake-ups; an empty one is none. The retry timer keeps one delay, so a pump that needs two arms once.
std::optional<std::chrono::milliseconds> EarliestWake(std::optional<std::chrono::milliseconds> a,
													   std::optional<std::chrono::milliseconds> b);

/// Owns the NNTP side of the daemon: the submit queue, the connections to the configured servers
/// and the server checks. Stop() cancels running work, waits for it and reports queued jobs as Canceled.
class NntpComponent final : public async::Component
{
public:
	/// @throws std::invalid_argument if servers are configured without a sinkFactory.
	/// @param control Executor for the queue pump, the timers and the idle pool. The caller owns it and keeps it
	///                running until this component is destroyed.
	/// @param executors hands out the connections' executors; it must outlive this component.
	/// @param connectors builds the connector of each server attempt; owned by this component.
	explicit NntpComponent(async::ExecutorPool& executors, std::unique_ptr<ConnectorFactory> connectors,
						   async::Executor control, NntpComponentConfig config = {});
	~NntpComponent() override;

	/// Called after a result is queued or a queued job is taken, so the owner can submit more. Called on any thread
	/// and must only post. Set before the first Submit().
	void SetProgressListener(std::function<void()> listener);

	/// False when the queue is full or the component is stopped; the job is not taken then.
	bool Submit(ArticleJob job);

	/// Free places in the submit queue.
	size_t Capacity();

	/// Drops queued jobs of the file and cancels its running ones; each is reported to Completions() as Canceled.
	void CancelFile(int64_t fileId);
	/// CancelFile for several files, with one pass over the queue and one over the running leases. The jobs of a
	/// file submitted later are not affected.
	void CancelFiles(std::span<const int64_t> fileIds);

	/// Byte-rate limit for article bodies across all connections; 0 means unlimited.
	void SetSpeedLimit(size_t bytesPerSec);

	/// Holds articles that are not forced (pause, quota) or lack extra priority (temp pause).
	/// Held articles stay queued and are admitted again when the hold is lifted.
	void SetPaused(bool paused, bool tempPaused);
	/// Replaces the pauses and the held files; called by the queue, which owns the files' pause state.
	void SetAdmission(Admission admission);

	/// Replaces the server list. Connections in use keep counting against the new maximum; idle
	/// connections of removed or inactive servers are closed. Jobs admitted under the old list
	/// are retried by the dispatcher, or reported Canceled if their server was removed.
	void SetServers(std::vector<ServerConfig> servers);

	CompletionQueue& Completions() noexcept { return m_completions; }

	/// Blocking; call from any thread except the network executor. Success means the server
	/// answered BODY for an unknown article (430) or sent the article (222).
	SessionOutcome TestServer(ServerCheck check);

	/// Cancels running work and waits until it has returned. Queued jobs are reported as Canceled.
	void Stop() noexcept override;

private:
	friend class NntpComponentTest;

	using Slot = NntpSlot;

	enum class PumpAction
	{
		Idle,
		Dial,
		Fail
	};
	// The pump's next step, decided under m_mutex. pending is set for Fail, dialAt for Idle.
	struct PumpDecision
	{
		PumpAction action{PumpAction::Idle};
		int serverId{0};
		Reservation reservation;
		std::optional<Pending> pending;
		std::optional<int64_t> dialAt;
		int64_t startsInMs{0}; // a server was skipped only because its session spacing has not elapsed; 0 if none
	};
	void Pump();
	PumpDecision NextActionLocked(int64_t now);
	std::vector<ArticleResult> TakeQueuedLocked(std::span<const int64_t> sortedFileIds); // caller holds m_mutex
	// A job submitted at or before its file's last cancel: caller holds m_mutex.
	bool CancelledLocked(const Pending& pending) const;
	// Sets the connection's depth from the server's wire timing, and logs a depth change; caller holds m_mutex.
	void FollowPipelineLocked(int serverId, PipelineWindow& pipeline);
	// Starts the lease on the slot, with no article: ArticleAttempt claims the articles when it runs. Returns false when
	// the lease cannot start (server removed or stopped): the caller completes the slot.
	bool StartLease(int serverId, Slot& slot, const Reservation& reservation);
	// Starts a lease that holds no article yet, on a new or an idle connection. False on bad_alloc, when the
	// reservation has been returned.
	bool Dial(const Reservation& reservation, int serverId);
	// Appends the next queued article this lease may serve to lease.members. False when none fits.
	bool ClaimArticle(LeaseState& lease);
	bool ClaimLocked(LeaseState& lease); // caller holds m_mutex
	// A dial was refused or timed out: the gate paces the server. A desired-server article spends a retry on a
	// network fault and fails when its retries are gone, or at once on a refusal.
	void DialRefused(LeaseState& lease, const SessionOutcome& outcome);
	// Gives back the connection of a lease that could not start, when no article was taken.
	void AbortLease(int serverId, const Reservation& reservation);
	Awaitable<void> RunLease(std::shared_ptr<LeaseState> lease, std::shared_ptr<asio::cancellation_signal> signal);
	void FinishLease(const std::shared_ptr<LeaseState>& lease,
					 const std::shared_ptr<asio::cancellation_signal>& signal);
	// Hooks of ArticleAttempt: each takes m_mutex, the attempt itself does not.
	void BeginRedial(LeaseState& lease);
	void EndProbe(LeaseState& lease, bool dialed);
	// Decides the undecided articles after a cancel: the cancelled files are reported Canceled, the rest requeued.
	void DecideCanceled(LeaseState& lease, const ArticleReport& report);
	// Settles the oldest article of the lease, then the rest in reverse, so requeued articles keep their order.
	void FinishFront(LeaseState& lease);
	void FinishUnsettled(LeaseState& lease);
	// Publishes the article when the dispatcher finished or failed it, or when it was canceled; requeues it otherwise.
	// Returns true when it requeued the article.
	bool FinishArticle(LeaseState& lease, Member member);
	// Returns the lease's connection to its server; the articles were settled by FinishArticle.
	void Complete(int serverId, Slot slot, Reservation reservation);
	// Takes the article by reference: it is moved only into the queue, so a failure before that leaves it to the caller.
	void Requeue(Pending&& pending);
	void ArmRetry(std::chrono::milliseconds delay);
	/// Posts fn to m_control as a counted handler; dropped once Stop() has closed the gate.
	/// @return true when fn was queued on m_control.
	bool PostControl(std::function<void()> fn) noexcept;
	/// Caller holds m_mutex. Queues one Pump unless a queued one has not read the state yet.
	void RequestPumpLocked();
	void NotifyProgress() noexcept;
	Slot TakeSlot(int serverId);
	PipelineMode ModeOf(int serverId); // locks m_mutex; configured mode, Auto when the server is unknown
	// A fetch of the server was refused for pipelining. The second refusal with no accepted fetch in between pins it and
	// returns the mode; other calls return nullopt. A Pipelined server is blocked (Deactivate) until SetServers; Auto
	// connections are pinned to one request at a time.
	std::optional<PipelineMode> PipeliningRefused(int serverId); // locks m_mutex
	void PipeliningAccepted(int serverId);						 // locks m_mutex; a fetch of the server got articles
	void ArmIdleSweep(std::chrono::steady_clock::duration delay);
	void SweepIdle();
	void CloseIdle(int serverId, Slot slot); // caller holds m_mutex
	void CloseIdleOf(int serverId);			 // caller holds m_mutex; control executor only, like TrimOldest
	void CloseSession(Slot slot);

	async::ExecutorPool& m_executors;
	std::unique_ptr<ConnectorFactory> m_connectors;
	ServerOutageLog m_outages;					 // any thread: connection attempts run on the network executors
	std::map<int, ServerConfig> m_serverConfigs; // guarded by m_mutex; replaced by SetServers
	PipeliningPolicy m_pipelining;				 // guarded by m_mutex; reset by SetServers
	ServerStatusLatency m_statusLatency;		 // locks its own mutex; any thread
	SinkFactory m_sinkFactory;
	NntpDispatcher m_dispatcher;			 // guarded by m_mutex
	IdlePool m_idle; // control executor only; Park, TrimOldest and ExtractExpired run under m_mutex
	std::mutex m_mutex;
	LeaseRegistry m_running; // guarded by m_mutex
	std::atomic<bool> m_stopped{false}; // written under m_mutex; read lock-free on the per-article path
	ArticleQueue m_queue; // guarded by m_mutex; Begin reads only the task fields that never change
	uint64_t m_submitCount{0}; // guarded by m_mutex; the submit position of the last job
	bool m_pumpPosted{false};  // guarded by m_mutex; set when a Pump is queued, cleared by Pump before it reads the state
	// File id -> submit position of its last cancel. Guarded by m_mutex.
	// shortcut: entries are never erased; upgrade if a measurement shows growth
	std::map<int64_t, uint64_t> m_cancelledThrough;
	size_t m_submitCapacity;
	int64_t m_retryInterval;
	std::chrono::milliseconds m_idleHold;
	SessionStartSpacing m_sessionStarts; // guarded by m_mutex
	ArticleClaimer m_claims;			 // refers to the members above, so it is declared after them
	ServerChecker m_checker;
	CompletionQueue m_completions;
	// Last, so the control thread is joined before m_mutex and the other members are destroyed.
	async::Executor m_control;			// dispatcher, queue pump and timers; owned by the caller
	async::WorkGate m_controlWork;		// counts handlers on m_control that use this component
	bool m_timersCancelled{false};		// control executor only: set by Stop() to disarm the timers
	std::mutex m_progressMutex;			// guards m_onProgress: the listener is called under it
	std::function<void()> m_onProgress; // see SetProgressListener()
	async::SteadyTimer m_retryTimer;
	async::SteadyTimer m_idleTimer; // closes idle slots whose hold has expired
	bool m_idleSweepArmed{false};	// control executor only
	RateLimiter m_rateLimiter;
	std::function<void(size_t)> m_onBodyBytes;
	ArticleAttempt m_attempt; // refers to the members above, so it is declared after them
};

} // namespace network::nntp

namespace async
{
template <> struct ComponentTraits<network::nntp::NntpComponent>
{
	static constexpr ComponentId Id = ComponentId::Nntp;
	static constexpr std::string_view Name = "nntp";
};
} // namespace async

#endif // NETWORK_NNTP_COMPONENT_H
