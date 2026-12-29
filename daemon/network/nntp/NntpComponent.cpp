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

#include <exception>
#include <algorithm>
#include <future>
#include <optional>
#include <stdexcept>

#include <boost/system/system_error.hpp>

#include "ArticleResults.h"
#include "GuardedCall.h"
#include "Log.h"
#include "NntpComponent.h"
#include "OutageReport.h"
#include "SessionProbe.h"
#include "Util.h"

namespace network::nntp
{

std::optional<std::chrono::milliseconds> EarliestWake(std::optional<std::chrono::milliseconds> a,
													   std::optional<std::chrono::milliseconds> b)
{
	if (!a)
	{
		return b;
	}
	if (!b)
	{
		return a;
	}
	return std::min(*a, *b);
}

// RFC 8305 §5 Connection Attempt Delay, applied to the session starts that follow a failed dial, at its recommended
// minimum of 100 ms.
constexpr std::chrono::milliseconds SESSION_START_INTERVAL{100};

NntpComponent::NntpComponent(async::ExecutorPool& executors, std::unique_ptr<ConnectorFactory> connectors,
							 async::Executor control, NntpComponentConfig config)
	: m_executors(executors), m_connectors(std::move(connectors)), m_sinkFactory(std::move(config.sinkFactory)),
	  m_dispatcher(config.retryInterval, config.articleRetries), m_submitCapacity(config.submitCapacity),
	  m_retryInterval(config.retryInterval), m_idleHold(config.idleHold), m_sessionStarts(SESSION_START_INTERVAL),
	  m_claims(m_queue, m_running, m_dispatcher, m_sessionStarts), m_checker(executors, m_connectors, m_mutex, m_stopped, m_running),
	  m_progressState(std::make_shared<ProgressState>()),
	  m_completions(std::make_shared<CompletionQueue>(
		  [progress = std::weak_ptr<ProgressState>(m_progressState)]
		  {
			  if (const std::shared_ptr<ProgressState> state = progress.lock())
			  {
				  RunProgressListener(*state);
			  }
		  })),
	  m_control(control), m_retryTimer(control), m_idleTimer(control),
	  m_attempt(*this, AttemptDeps{
		  .idleProbeAfter = config.idleProbeAfter,
		  .connectors = m_connectors,
		  .sinkFactory = m_sinkFactory,
		  .outages = m_outages,
		  .rateLimiter = m_rateLimiter,
		  .onReceivedBytes = m_onReceivedBytes,
		  .crcCheck = config.crcCheck,
		  .rawArticle = config.rawArticle,
	  })
{
	if (!m_connectors)
	{
		throw std::invalid_argument("NntpComponent: a connectorFactory is required");
	}
	if (!config.servers.empty() && !m_sinkFactory)
	{
		throw std::invalid_argument("NntpComponent: servers need a sinkFactory");
	}
	m_onReceivedBytes = std::move(config.onReceivedBytes);
	SetServers(std::move(config.servers));
}

void NntpComponent::SetServers(std::vector<ServerConfig> servers)
{
	std::vector<ServerView> views;
	std::map<int, ServerConfig> configs;
	for (auto& server : servers)
	{
		server.view.active = server.maxConnections > 0 && !server.view.quotaBlocked;
		server.view.connections = server.maxConnections;
		server.view.freeConnections = server.maxConnections;
		views.push_back(server.view);
		configs.emplace(server.view.id, std::move(server));
	}
	const bool newUsable = std::ranges::any_of(configs, [](const auto& entry)
		{ return entry.second.view.active; });
	const bool allQuotaBlocked = !configs.empty() && std::ranges::all_of(configs, [](const auto& entry)
		{ return entry.second.view.quotaBlocked; });
	const bool hasConfig = !configs.empty();

	bool oldUsable = true;
	std::shared_ptr<std::vector<int>> reloaded;
	std::vector<LeaseRegistry::CancelTarget> cancelTargets;
	std::vector<int64_t> cancelFiles;
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		oldUsable = m_usable;
		std::vector<int> quotaBlocked;
		reloaded = std::make_shared<std::vector<int>>(m_servers.ChangedBy(configs, quotaBlocked));
		if (!newUsable)
		{
			CollectAllWorkLocked(cancelFiles, cancelTargets);
		}
		else if (!quotaBlocked.empty())
		{
			cancelTargets = m_running.TargetsForServers(quotaBlocked);
		}
		m_usable = newUsable;
		m_servers.Replace(std::move(configs));
		m_dispatcher.SetServers(std::move(views));
	}
	LeaseRegistry::Deliver(cancelTargets);
	if (oldUsable && !newUsable)
	{
		const char* why = allQuotaBlocked ? "all configured servers reached their download quota"
						  : !hasConfig	  ? "no servers configured"
										  : "all configured servers are disabled";
		warn("No usable news servers: %s; queued downloads paused", why);
	}
	else if (!oldUsable && newUsable)
	{
		info("News server available; resuming queued downloads");
	}
	if (!newUsable && !cancelFiles.empty())
	{
		RunGuarded("no-server cancel", [&] { CancelFiles(cancelFiles); });
	}
	if (oldUsable != newUsable && newUsable)
	{
		NotifyProgress();
	}
	RunGuarded("server reload callback",
			   [&] { PostControl([this, reloaded] { CloseIdleServersAndPump(*reloaded); }); });
}

void NntpComponent::CloseIdleServersAndPump(const std::vector<int>& serverIds)
{
	RunGuarded("idle close",
			   [&]
			   {
				   std::lock_guard<std::mutex> lock(m_mutex);
				   for (const int serverId : serverIds)
				   {
					   CloseIdleOf(serverId);
				   }
			   });
	Pump();
}

// Everything queued or running, for a configuration with no usable server: files go to CancelFiles, leases that hold
// no article yet (still dialing) are signalled directly.
void NntpComponent::CollectAllWorkLocked(std::vector<int64_t>& files, std::vector<LeaseRegistry::CancelTarget>& targets)
{
	for (const Pending& pending : m_queue)
	{
		files.push_back(pending.job.fileId);
	}
	for (const auto& [key, running] : m_running.Entries())
	{
		files.insert(files.end(), running.fileIds.begin(), running.fileIds.end());
		if (running.fileIds.empty())
		{
			targets.push_back(LeaseRegistry::CancelTarget{running.signal, running.executor, running.serverId});
		}
	}
}

bool NntpComponent::HasUsableServer() const
{
	std::lock_guard<std::mutex> lock(m_mutex);
	return m_dispatcher.HasUsableServer();
}

bool NntpComponent::ServerMayDial(int serverId) const
{
	std::lock_guard<std::mutex> lock(m_mutex);
	return m_dispatcher.MayDial(serverId);
}

int64_t FileTimeOnSteadyClock(int64_t fileTime, int64_t calendarNow, int64_t steadyNow) noexcept
{
	return fileTime > 0 ? steadyNow - (calendarNow - fileTime) : steadyNow;
}

bool NntpComponent::Submit(ArticleJob job)
{
	const int64_t fileTime =
		FileTimeOnSteadyClock(job.fileTime, static_cast<int64_t>(Util::CurrentTime()), SteadyNowSeconds());
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		if (m_stopped || m_queue.size() >= m_submitCapacity)
		{
			return false;
		}
		ArticleTask task = m_dispatcher.Begin(fileTime, job.desiredServerId, job.force, job.extraPriority);
		task.fileId = job.fileId;
		task.directRenameProbe = job.directRenameProbe;
		task.failedServers = std::move(job.triedServers);
		m_completions->Reserve();
		m_queue.PushBack(Pending{std::move(job), std::move(task), m_cancels.NextPosition()});
		RequestPumpLocked();
	}
	return true;
}

size_t NntpComponent::Capacity() const
{
	std::lock_guard<std::mutex> lock(m_mutex);
	return m_queue.size() >= m_submitCapacity ? 0 : m_submitCapacity - m_queue.size();
}

void NntpComponent::SetSpeedLimit(size_t bytesPerSec) { m_rateLimiter.SetRateLimit(bytesPerSec, RateLimiter::NowNs()); }

void NntpComponent::SetAdmission(Admission admission)
{
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		m_dispatcher.SetAdmission(std::move(admission));
		RequestPumpLocked();
	}
}

void NntpComponent::SetPaused(bool paused, bool tempPaused)
{
	std::lock_guard<std::mutex> lock(m_mutex);
	m_dispatcher.SetPauseFlags(paused, tempPaused);
	RequestPumpLocked();
}

void NntpComponent::CancelFile(int64_t fileId)
{
	const int64_t fileIds[] = {fileId};
	CancelFiles(fileIds);
}

// Records the cancel of the sorted files and takes their queued jobs out of the queue. Everything fallible is built
// before any state changes, so a throw leaves queue and leases as they were.
NntpComponent::CancelBatch NntpComponent::MarkCancelledLocked(const std::vector<int64_t>& sorted)
{
	CancelBatch batch;
	const auto taken = [&sorted](const Pending& pending)
	{ return std::ranges::binary_search(sorted, pending.job.fileId); };
	for (const Pending& pending : m_queue)
	{
		if (taken(pending))
		{
			batch.canceled.push_back(CanceledArticleResult(pending));
		}
	}
	batch.targets = m_running.TargetsForFiles(sorted);
	batch.idleServers.reserve(batch.targets.size());
	for (const LeaseRegistry::CancelTarget& target : batch.targets)
	{
		batch.idleServers.push_back(target.serverId);
	}
	m_cancels.Record(sorted);
	// Dropping the queued jobs cannot throw.
	m_queue.EraseIf(taken);
	return batch;
}

void NntpComponent::CancelFiles(std::span<const int64_t> fileIds)
{
	if (fileIds.empty())
	{
		return;
	}
	std::vector<int64_t> sorted(fileIds.begin(), fileIds.end());
	std::ranges::sort(sorted);
	CancelBatch batch;
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		batch = MarkCancelledLocked(sorted);
	}
	std::vector<int>& idleServers = batch.idleServers;
	LeaseRegistry::Deliver(batch.targets);
	for (auto& result : batch.canceled)
	{
		PushResultBestEffort(*m_completions, std::move(result));
	}
	// Parked sessions hold the provider's connection limit, so a cancel that frees a lease closes that server's
	// parked sessions. A cancel with only queued jobs did not free a lease and keeps idle sessions.
	std::ranges::sort(idleServers);
	idleServers.erase(std::unique(idleServers.begin(), idleServers.end()), idleServers.end());
	if (!idleServers.empty())
	{
		PostControl([this, idleServers = std::move(idleServers)] { CloseIdleServersAndPump(idleServers); });
	}
	RunGuarded("cancel log",
			   [&]
			   {
				   debug("Canceling %zu file(s): %zu queued article(s) dropped, %zu running lease(s) signalled",
						 fileIds.size(), batch.canceled.size(), batch.targets.size());
			   });
}

void NntpComponent::WithdrawFiles(std::span<const int64_t> fileIds)
{
	if (fileIds.empty())
	{
		return;
	}
	std::vector<int64_t> sorted(fileIds.begin(), fileIds.end());
	std::ranges::sort(sorted);
	const auto taken = [&sorted](const Pending& pending)
	{ return std::ranges::binary_search(sorted, pending.job.fileId); };
	std::vector<ArticleResult> dropped;
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		for (const Pending& pending : m_queue)
		{
			if (taken(pending))
			{
				dropped.push_back(CanceledArticleResult(pending));
			}
		}
		// Dropping the queued jobs cannot throw. Running leases keep their claimed articles and connections.
		m_queue.EraseIf(taken);
	}
	const size_t droppedCount = dropped.size();
	for (auto& result : dropped)
	{
		PushResultBestEffort(*m_completions, std::move(result));
	}
	RunGuarded("withdraw log",
			   [&] { debug("Withdrawing %zu file(s): %zu queued article(s) dropped", fileIds.size(), droppedCount); });
}

void NntpComponent::Pump()
{
	while (true)
	{
		const int64_t now = SteadyNowSeconds();
		PumpDecision next;
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			m_pumpPosted = false;
			next = NextActionLocked(now);
		}
		switch (next.action)
		{
			case PumpAction::Idle:
			{
				// Nothing can be taken now: the next event wakes the pump, and only a paced server needs a timer for
				// its dial.
				std::optional<std::chrono::milliseconds> dialIn;
				if (next.dialAt)
				{
					dialIn = std::chrono::seconds(*next.dialAt - now);
				}
				std::optional<std::chrono::milliseconds> startIn;
				if (next.startsInMs > 0)
				{
					startIn = std::chrono::milliseconds(next.startsInMs);
				}
				std::optional<std::chrono::milliseconds> pinIn;
				if (next.pinEndsInMs > 0)
				{
					pinIn = std::chrono::milliseconds(next.pinEndsInMs);
				}
				if (const auto wake = EarliestWake(EarliestWake(dialIn, startIn), pinIn))
				{
					ArmRetry(*wake);
				}
				return;
			}
			case PumpAction::Dial:
				// Every lease starts without an article: its connection is opened or taken, then ArticleAttempt claims
				// the articles. The head stays queued until that claim.
				if (!Dial(next.reservation, next.serverId))
				{
					ArmRetry(RETRY_DELAY);
					return;
				}
				break;
			case PumpAction::Fail:
			case PumpAction::Cancel:
				PushResultBestEffort(*m_completions, std::move(*next.result));
				break;
		}
	}
}

// Decides the pump's next action under m_mutex. A job that is neither leased nor failed stays in the queue, so
// Capacity() does not change on Wait.
NntpComponent::PumpDecision NntpComponent::NextActionLocked(int64_t now)
{
	PumpDecision decision;
	// A pipelining pin that ended puts its server back into selection before the scan.
	for (const int serverId : m_servers.TakeLapsedPipelining())
	{
		m_dispatcher.Activate(serverId);
	}
	if (m_stopped || m_queue.empty())
	{
		return decision;
	}
	int64_t startsInMs = 0;
	const auto [chosen, acquired] = m_claims.Scan(now, SteadyNowMs(), startsInMs);
	if (chosen == m_queue.end())
	{
		decision.dialAt = m_dispatcher.NextDialAt(now);
		decision.startsInMs = startsInMs;
		if (const auto expiry = m_servers.NextPipeliningExpiry())
		{
			const auto untilExpiry =
				std::chrono::duration_cast<std::chrono::milliseconds>(*expiry - RefusalPolicy::Clock::now());
			decision.pinEndsInMs = std::max<int64_t>(1, untilExpiry.count());
		}
		return decision;
	}
	decision.serverId = acquired.serverId;
	decision.reservation = acquired.reservation;
	if (acquired.step == Step::Leased)
	{
		if (CancelledLocked(*chosen))
		{
			// The cancel raced with the scan: give the reservation back and report the job canceled without dialing.
			m_dispatcher.ReleaseConnection(acquired.reservation, acquired.serverId, false);
			decision.result = CanceledArticleResult(*chosen);
			m_queue.Erase(chosen);
			decision.action = PumpAction::Cancel;
			return decision;
		}
		decision.action = PumpAction::Dial;
		return decision;
	}
	if (CancelledLocked(*chosen))
	{
		decision.result = CanceledArticleResult(*chosen);
		m_queue.Erase(chosen);
		decision.action = PumpAction::Cancel;
		return decision;
	}
	decision.result = MakeArticleResult(*chosen, 0, ReportOf(ArticleOutcome::Failed, Error::None));
	m_queue.Erase(chosen);
	decision.action = PumpAction::Fail;
	return decision;
}

// Requeue checks each job that returns to the queue, and Submit takes a position after every recorded cancel. The
// queue paths still treat a marked job as canceled defensively, so a race cannot hand it to a server.
void NntpComponent::ForgetFile(int64_t fileId)
{
	std::lock_guard<std::mutex> lock(m_mutex);
	m_cancels.Forget(fileId);
}

bool NntpComponent::CancelledLocked(const Pending& pending) const
{
	return m_cancels.Covers(pending.job.fileId, pending.submitSeq);
}

void NntpComponent::ArmRetry(std::chrono::milliseconds delay)
{
	// Each armed timer holds a ticket until its handler runs, so Stop() waits for it; a cancelled timer still runs its
	// handler.
	auto gate = m_controlWork.Enter();
	if (m_timersCancelled || !gate)
	{
		return;
	}
	RunGuarded("retry timer arm",
			   [&]
			   {
				   m_retryTimer.expires_after(delay);
				   m_retryTimer.async_wait(
					   [this, ticket = std::move(*gate)](const boost::system::error_code& ec)
					   {
						   if (!ec)
						   {
							   RunGuarded("retry timer", [this] { Pump(); });
						   }
					   });
			   });
}

void NntpComponent::ArmIdleSweep(std::chrono::steady_clock::duration delay)
{
	auto gate = m_controlWork.Enter();
	if (m_timersCancelled || !gate)
	{
		return;
	}
	RunGuarded("idle sweep timer arm",
			   [&]
			   {
				   m_idleTimer.expires_after(delay);
				   m_idleTimer.async_wait(
					   [this, ticket = std::move(*gate)](const boost::system::error_code& ec)
					   {
						   if (!ec)
						   {
							   RunGuarded("idle sweep timer", [this] { SweepIdle(); });
						   }
					   });
				   m_idleSweepArmed = true; // only once the timer really exists, or no sweep would be armed
			   });
}

bool NntpComponent::PostControl(std::function<void()> fn) noexcept
{
	return async::PostCounted(m_controlWork, m_control, std::move(fn));
}

// A state change made after Pump clears the mark posts another Pump, so no change is left without one. The mark is set
// only when the post was queued: a dropped post must not leave it set with no Pump behind it.
void NntpComponent::RequestPumpLocked()
{
	if (m_pumpPosted)
	{
		return;
	}
	m_pumpPosted = PostControl([this] { Pump(); });
}

void NntpComponent::SetProgressListener(std::function<void()> listener)
{
	std::lock_guard<std::mutex> lock(m_progressState->mutex);
	m_progressState->listener = std::move(listener);
}

void NntpComponent::RunProgressListener(ProgressState& state) noexcept
{
	RunGuarded("progress listener",
			   [&]
			   {
				   std::lock_guard<std::mutex> lock(state.mutex);
				   if (state.listener)
				   {
					   state.listener();
				   }
			   });
}

// Under the listener mutex, so once SetProgressListener({}) returns no call is in progress or will start.
void NntpComponent::NotifyProgress() noexcept { RunProgressListener(*m_progressState); }

// Closes every idle slot unused for idleHold and re-arms for the oldest remaining one.
void NntpComponent::SweepIdle()
{
	m_idleSweepArmed = false;
	const auto now = std::chrono::steady_clock::now();
	std::optional<std::chrono::steady_clock::time_point> nextDue;
	RunGuarded("idle sweep",
			   [&]
			   {
				   std::lock_guard<std::mutex> lock(m_mutex);
				   for (IdlePool::Expired& expired : m_idle.ExtractExpired(now, m_idleHold, nextDue))
				   {
					   RunGuarded("idle close", [&] { CloseIdle(expired.serverId, std::move(expired.slot)); });
				   }
			   });
	if (nextDue)
	{
		ArmIdleSweep(*nextDue - now);
	}
}

// The session leaves the pool. An asio socket is destroyed on the executor it was created on, so the
// close is posted there; an idle slot has no operation in flight, so the post only moves the destructor.
void NntpComponent::CloseIdle(int serverId, Slot slot)
{
	if (slot.connection->IsOpen())
	{
		m_dispatcher.ReleaseIdleSession(serverId);
	}
	CloseSession(std::move(slot));
}

void NntpComponent::CloseIdleOf(int serverId)
{
	while (std::optional<Slot> idle = m_idle.TakeNewest(serverId))
	{
		RunGuarded("idle close", [&] { CloseIdle(serverId, std::move(*idle)); });
	}
}

// For a session the dispatcher never counted as idle: its lease holds it, or it was not kept.
// Detached on the session's own executor: the QUIT is bounded by QUIT_TIMEOUT and the control executor never waits on it.
void NntpComponent::CloseSession(Slot slot)
{
	asio::co_spawn(slot.executor, QuitIdleSession(std::move(slot.connection)), asio::detached);
}

NntpComponent::Slot NntpComponent::TakeSlot(int serverId)
{
	if (std::optional<Slot> idle = m_idle.TakeNewest(serverId))
	{
		return std::move(*idle);
	}
	// A new connection takes its server's mode.
	return Slot{std::make_unique<ConnectionSlot>(LimitsForServer(serverId)), m_executors.Next()};
}

PipelineLimits NntpComponent::LimitsForServer(int serverId)
{
	std::lock_guard<std::mutex> lock(m_mutex);
	return m_servers.Limits(serverId);
}

std::optional<PipelineMode> NntpComponent::PipeliningRefused(int serverId)
{
	std::lock_guard<std::mutex> lock(m_mutex);
	const std::optional<PipelineMode> mode = m_servers.RefusePipelining(serverId);
	if (mode == PipelineMode::Pipelined)
	{
		m_dispatcher.Deactivate(serverId);
	}
	return mode;
}

void NntpComponent::PipeliningAccepted(int serverId)
{
	std::lock_guard<std::mutex> lock(m_mutex);
	m_servers.AcceptPipelining(serverId);
}

bool NntpComponent::BodyUnsupported(int serverId)
{
	std::lock_guard<std::mutex> lock(m_mutex);
	return m_servers.BodyUnsupported(serverId);
}

bool NntpComponent::BodyRejected(int serverId)
{
	std::lock_guard<std::mutex> lock(m_mutex);
	return m_servers.RejectBody(serverId);
}

SessionOutcome NntpComponent::TestServer(ServerCheck check)
{
	return m_checker.Check(std::move(check));
}

NntpComponent::~NntpComponent()
{
	Stop(); // the timer lives on m_control, so it must be cancelled before the members are destroyed
}

void NntpComponent::Stop() noexcept
{
	// Cleared first and outside m_mutex, so no listener call starts during teardown and a listener that takes m_mutex
	// cannot deadlock with Stop.
	RunGuarded("progress listener clear",
			   [&]
			   {
				   std::lock_guard<std::mutex> lock(m_progressState->mutex);
				   m_progressState->listener = nullptr;
			   });

	bool alreadyStopped = false;
	RunGuarded("stop cancel",
			   [&]
			   {
				   std::lock_guard<std::mutex> lock(m_mutex);
				   alreadyStopped = m_stopped;
				   if (!m_stopped)
				   {
					   m_stopped = true;
					   m_running.CancelAll();
				   }
			   });
	if (alreadyStopped)
	{
		return; // idempotent: the destructor repeats the runtime's Stop()
	}
	RunGuarded("stop wait",
			   [&]
			   {
				   std::unique_lock<std::mutex> lock(m_mutex);
				   m_running.WaitEmpty(lock);
			   });
	std::deque<Pending> queued;
	RunGuarded("stop queue drain",
			   [&]
			   {
				   std::lock_guard<std::mutex> lock(m_mutex);
				   queued = m_queue.TakeAll();
			   });

	// No lease or check runs any more. The timers are cancelled on their executor; each idle session leaves with a
	// QUIT on its own executor. Waiting for the futures keeps the sessions from outliving the members they use.
	// Then the gate waits for the handlers still queued on the control executor, which the caller keeps running.
	std::vector<std::future<void>> quits;
	RunGuarded("stop control dispatch", [&] { quits = QuitIdleSessionsOnControl(); });
	// A session that never starts (its executor already stopped) must not hold Stop(); the bound leaves room for the
	// QUIT deadline, and a late session touches only its own connection.
	const auto quitsDeadline = std::chrono::steady_clock::now() + QUIT_TIMEOUT * 2;
	for (std::future<void>& quit : quits)
	{
		RunGuarded("quit wait", [&] { quit.wait_until(quitsDeadline); });
	}
	RunGuarded("stop control gate", [&] { m_controlWork.CloseAndWait(); });

	for (Pending& pending : queued)
	{
		PushResultBestEffort(*m_completions, TakeResult(std::move(pending), 0, CanceledReport()));
	}
}

std::vector<std::future<void>> NntpComponent::QuitIdleSessionsOnControl()
{
	return asio::dispatch(m_control, asio::use_future(
									  [this]
									  {
										  m_timersCancelled = true;
										  RunGuarded("retry timer cancel", [this] { m_retryTimer.cancel(); });
										  RunGuarded("idle timer cancel", [this] { m_idleTimer.cancel(); });
										  std::vector<std::future<void>> sessions;
										  RunGuarded("idle drain",
													 [&]
													 {
														 for (NntpSlot& slot : m_idle.DrainAll())
														 {
															 // Stop() is noexcept: a session that cannot be spawned is dropped.
															 RunGuarded("quit spawn",
																		[&]
																		{
																			sessions.push_back(asio::co_spawn(
																				slot.executor,
																				QuitIdleSession(std::move(slot.connection)),
																				asio::use_future));
																		});
														 }
													 });
										  return sessions;
									  }))
		.get();
}

} // namespace network::nntp
