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

#include <cassert>
#include <exception>
#include <algorithm>
#include <format>
#include <future>
#include <limits>
#include <new>
#include <optional>
#include <random>
#include <stdexcept>

#include <boost/asio/error.hpp>
#include <boost/system/system_error.hpp>

#include "ArticleDeadline.h"
#include "Log.h"
#include "NntpComponent.h"
#include "PipelineWindow.h"
#include "SessionProbe.h"

namespace network::nntp
{

namespace
{

// Cancellation reaches a nested co_await as operation_aborted, which Connection rethrows; other operations report
// Error::Canceled as a value. Any other exception is an article failure: a Canceled report is requeued without limit.
ArticleReport ReportForException(std::exception_ptr failure)
{
	ArticleReport report;
	report.outcome = ArticleOutcome::Failed;
	report.error = Error::LocalFailure;
	try
	{
		std::rethrow_exception(failure);
	}
	catch (const boost::system::system_error& error)
	{
		if (error.code() == asio::error::operation_aborted)
		{
			report.outcome = ArticleOutcome::Canceled;
			report.error = Error::Canceled;
		}
	}
	catch (const std::bad_alloc&)
	{
		report.error = Error::ResourceExhausted;
	}
	catch (...)
	{
	}
	return report;
}

// One line per new cause of an outage, not one per retry. Credential and TLS failures are errors: retrying
// cannot fix them until the configuration changes.
void ReportConnectFailure(ServerOutageLog& outages, int64_t retryInterval, const ServerCheck& server,
						  const SessionOutcome& failure)
{
	if (!outages.RecordFailure(server.name, failure.error, ServerOutageLog::Clock::now()))
	{
		return;
	}
	const bool configFault = failure.error == Error::NntpAuthRequired || failure.error == Error::NntpAuthRejected ||
							 failure.error == Error::NntpEncryptionRequired || failure.error == Error::TlsVerifyFailed;
	const std::string message = failure.Describe(server.name, server.host);
	if (configFault)
	{
		error("%s; retrying in up to %i sec", message.c_str(), (int)retryInterval);
	}
	else
	{
		warn("%s; retrying in up to %i sec", message.c_str(), (int)retryInterval);
	}
}

// shortcut: fixed re-check interval while no server can take the next article, no backoff
constexpr auto RETRY_DELAY = std::chrono::milliseconds(100);

// Session spacing is measured on a monotonic clock: a wall-clock step must not release or hold a server.
int64_t SteadyMs()
{
	return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
		.count();
}

// Dial gates and retry timing use the monotonic clock too, in seconds. Its epoch is arbitrary, so nothing persists it.
int64_t Now()
{
	return SteadyMs() / 1000;
}

ArticleResult MakeResult(const ArticleJob& job, int serverId, const ArticleReport& report)
{
	return ArticleResult{job.fileId, job.messageId, serverId, report, job.token};
}

} // namespace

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
	  m_claims(m_queue, m_running, m_dispatcher, m_sessionStarts), m_checker(executors, m_connectors, m_mutex, m_stopped, m_running), m_completions([this] { NotifyProgress(); }),
	  m_control(control), m_retryTimer(control), m_idleTimer(control),
	  m_attempt(AttemptDeps{
		  .idleProbeAfter = config.idleProbeAfter,
		  .crcCheck = config.crcCheck,
		  .rawArticle = config.rawArticle,
		  .articleTimeout = config.articleTimeout,
		  .connectors = m_connectors,
		  .sinkFactory = m_sinkFactory,
		  .outages = m_outages,
		  .statusLatency = m_statusLatency,
		  .rateLimiter = m_rateLimiter,
		  .onBodyBytes = m_onBodyBytes,
		  .hooks = AttemptHooks{
			  .claim = [this](LeaseState& lease) { return ClaimArticle(lease); },
			  .finish = [this](LeaseState& lease) { FinishFront(lease); },
			  .dialRefused = [this](LeaseState& lease, const SessionOutcome& outcome) { DialRefused(lease, outcome); },
			  .redialStarted = [this](LeaseState& lease) { BeginRedial(lease); },
			  .probeEnded = [this](LeaseState& lease, bool dialed) { EndProbe(lease, dialed); },
			  .pipeliningRefused = [this](int serverId) { return PipeliningRefused(serverId); },
			  .pipeliningAccepted = [this](int serverId) { PipeliningAccepted(serverId); },
			  .postPump = [this] { std::lock_guard<std::mutex> lock(m_mutex); RequestPumpLocked(); },
			  .canceled = [this](LeaseState& lease, const ArticleReport& report) { DecideCanceled(lease, report); },
		  }})
{
	if (!m_connectors)
	{
		throw std::invalid_argument("NntpComponent: a connectorFactory is required");
	}
	if (!config.servers.empty() && !m_sinkFactory)
	{
		throw std::invalid_argument("NntpComponent: servers need a sinkFactory");
	}
	m_onBodyBytes = std::move(config.onBodyBytes);
	SetServers(std::move(config.servers));
}

// An open session was lost: the re-dial counts as a dial start for the gate. It is not a failed dial, so it adds no
// session spacing.
void NntpComponent::BeginRedial(LeaseState& lease)
{
	std::lock_guard<std::mutex> lock(m_mutex);
	m_dispatcher.DialStarted(lease.serverId, Now());
	lease.reservation.probing = true;
}

// Ends the lease's probe, if it holds one, with the outcome of its connection attempt.
void NntpComponent::EndProbe(LeaseState& lease, bool dialed)
{
	std::lock_guard<std::mutex> lock(m_mutex);
	if (lease.reservation.probing)
	{
		if (dialed)
		{
			m_dispatcher.DialSucceeded(lease.serverId, Now());
		}
		else
		{
			m_dispatcher.DialAbandoned(lease.serverId);
		}
	}
	lease.reservation.probing = false;
}

void NntpComponent::SetServers(std::vector<ServerConfig> servers)
{
	std::vector<ServerView> views;
	std::map<int, ServerConfig> configs;
	for (auto& server : servers)
	{
		server.view.active = server.maxConnections > 0;
		server.view.connections = server.maxConnections;
		server.view.freeConnections = server.maxConnections;
		views.push_back(server.view);
		configs.emplace(server.view.id, std::move(server));
	}
	// Measurements restart with the configuration: a reload does not carry a server's load over.
	std::vector<int> serverIds;
	serverIds.reserve(configs.size());
	std::ranges::for_each(configs, [&serverIds](const auto& entry) { serverIds.push_back(entry.first); });
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		m_pipelining.Reset(serverIds);
		m_serverConfigs = std::move(configs);
		m_dispatcher.SetServers(std::move(views));
	}
	m_statusLatency.Clear();
	PostControl(
		[this]
		{
			{
				std::lock_guard<std::mutex> lock(m_mutex);
				const auto keepOf = [this](int serverId)
				{
					const auto config = m_serverConfigs.find(serverId);
					return config == m_serverConfigs.end() ? size_t{0} : static_cast<size_t>(config->second.maxConnections);
				};
				for (IdlePool::Expired& excess : m_idle.TrimOldest(keepOf))
				{
					CloseIdle(excess.serverId, std::move(excess.slot));
				}
			}
			Pump();
		});
}

bool NntpComponent::Submit(ArticleJob job)
{
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		if (m_stopped || m_queue.size() >= m_submitCapacity)
		{
			return false;
		}
		ArticleTask task = m_dispatcher.Begin(job.fileTime, job.desiredServerId, job.force, job.extraPriority);
		task.fileId = job.fileId;
		task.directRenameProbe = job.directRenameProbe;
		task.failedServers = std::move(job.triedServers);
		m_queue.PushBack(Pending{std::move(job), std::move(task), ++m_submitCount});
		RequestPumpLocked();
	}
	return true;
}

size_t NntpComponent::Capacity()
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

std::vector<ArticleResult> NntpComponent::TakeQueuedLocked(std::span<const int64_t> sortedFileIds)
{
	auto taken = [sortedFileIds](const Pending& pending)
	{ return std::ranges::binary_search(sortedFileIds, pending.job.fileId); };
	// The results are built before the queue changes: a throw while allocating one must not come after jobs are gone.
	std::vector<ArticleResult> canceled;
	for (const Pending& pending : m_queue)
	{
		if (taken(pending))
		{
			ArticleResult result = MakeResult(pending.job, 0, CanceledReport());
			result.triedServers = pending.task.failedServers;
			canceled.push_back(std::move(result));
		}
	}
	m_queue.EraseIf(taken);
	return canceled;
}

void NntpComponent::CancelFile(int64_t fileId)
{
	const int64_t fileIds[] = {fileId};
	CancelFiles(fileIds);
}

void NntpComponent::CancelFiles(std::span<const int64_t> fileIds)
{
	if (fileIds.empty())
	{
		return;
	}
	std::vector<int64_t> sorted(fileIds.begin(), fileIds.end());
	std::ranges::sort(sorted);
	std::vector<ArticleResult> canceled;
	size_t running = 0;
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		// Recorded before any job is dropped: if an allocation throws here, the queue is still as it was.
		for (const int64_t fileId : sorted)
		{
			m_cancelledThrough[fileId] = m_submitCount;
		}
		running = m_running.CancelFiles(sorted);
		canceled = TakeQueuedLocked(sorted);
	}
	debug("Canceling %zu file(s): %zu queued article(s) dropped, %zu running lease(s) signalled", fileIds.size(),
		  canceled.size(), running);
	const bool freesSlots = running + canceled.size() > 0;
	for (auto& result : canceled)
	{
		m_completions.Push(std::move(result));
	}
	if (freesSlots)
	{
		// Parked sessions hold the provider's connection limit, so a cancel that frees a lease also closes them.
		PostControl(
			[this]
			{
				{
					std::lock_guard<std::mutex> lock(m_mutex);
					for (const auto& [serverId, config] : m_serverConfigs)
					{
						CloseIdleOf(serverId);
					}
				}
				Pump();
			});
	}
}

void NntpComponent::Pump()
{
	while (true)
	{
		const int64_t now = Now();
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
				if (const auto wake = EarliestWake(dialIn, startIn))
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
				m_completions.Push(MakeResult(next.pending->job, 0, ReportOf(ArticleOutcome::Failed, Error::None)));
				break;
		}
	}
}

// Decides the pump's next action under m_mutex. A job that is neither leased nor failed stays in the queue, so
// Capacity() does not change on Wait.
NntpComponent::PumpDecision NntpComponent::NextActionLocked(int64_t now)
{
	PumpDecision decision;
	if (m_stopped || m_queue.empty())
	{
		return decision;
	}
	int64_t startsInMs = 0;
	const auto [chosen, acquired] = m_claims.Scan(now, SteadyMs(), startsInMs);
	if (chosen == m_queue.end())
	{
		decision.dialAt = m_dispatcher.NextDialAt(now);
		decision.startsInMs = startsInMs;
		return decision;
	}
	decision.serverId = acquired.serverId;
	decision.reservation = acquired.reservation;
	if (acquired.step == Step::Leased)
	{
		decision.action = PumpAction::Dial;
		return decision;
	}
	decision.pending = std::move(*chosen);
	m_queue.Erase(chosen);
	decision.action = PumpAction::Fail;
	return decision;
}

void NntpComponent::FollowPipelineLocked(int serverId, PipelineWindow& pipeline)
{
	// A Sequential server, or one that refused pipelining, holds every connection of it at one request at its next
	// claim, whatever the load says. A reload that lifts the pin lets the next claim restore the load's depth.
	const auto config = m_serverConfigs.find(serverId);
	const bool sequential = config != m_serverConfigs.end() && config->second.pipelining == PipelineMode::Sequential;
	const bool pinned = sequential || m_pipelining.IsRejected(serverId);
	pipeline.SetPinned(pinned);
	if (pinned)
	{
		pipeline.Follow(1);
		return;
	}
	if (config == m_serverConfigs.end())
	{
		return;
	}
	// The connections serving the server now: leases in progress plus idle sessions. An idle session holds no
	// reservation, so the two do not overlap. At least one, so the division in the depth is defined.
	const size_t connections =
		std::max<size_t>(1, static_cast<size_t>(m_dispatcher.InUse(serverId)) + m_idle.Count(serverId));
	// The depth never exceeds MAX_PIPELINE_DEPTH, so counting more than that many per connection cannot change it.
	const std::optional<size_t> depth = m_pipelining.Depth(serverId, SteadyMs() / 1000, connections,
														   m_queue.QueuedFor(serverId, MAX_PIPELINE_DEPTH * connections));
	if (!depth)
	{
		return;
	}
	const size_t before = pipeline.Window();
	pipeline.Follow(*depth);
	if (pipeline.Window() != before)
	{
		detail("Pipeline %s: %zu -> %zu (connections %zu)", config->second.connect.name.c_str(), before,
			   pipeline.Window(), connections);
	}
}

// The connection is dropped with the failed lease, so it is not counted as a live session.
void NntpComponent::AbortLease(int serverId, const Reservation& reservation)
{
	std::lock_guard<std::mutex> lock(m_mutex);
	m_dispatcher.ReleaseConnection(reservation, serverId, false);
}

bool NntpComponent::StartLease(int serverId, Slot& slot, const Reservation& reservation)
{
	auto signal = std::make_shared<asio::cancellation_signal>();
	auto lease = std::make_shared<LeaseState>();
	lease->reservation = reservation;
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		const auto config = m_serverConfigs.find(serverId);
		// A server removed by SetServers after Acquire has no config: the lease does not start.
		if (m_stopped || config == m_serverConfigs.end())
		{
			return false;
		}
		lease->connect = config->second.connect; // may throw bad_alloc before the registration below
		Running running{signal, slot.executor, LeaseKind::Dial, {}, false};
		running.fileIds.reserve(MAX_PIPELINE_DEPTH);
		m_running.Add(signal.get(), std::move(running));
	}
	lease->serverId = serverId;
	lease->key = signal.get();
	lease->slot = std::move(slot);
	const auto executor = lease->slot.executor;
	try
	{
		// The coroutine awaits nothing after ArticleAttempt::Run, so a Stop() cancellation cannot skip FinishLease.
		asio::co_spawn(
			executor, RunLease(lease, signal),
			asio::bind_cancellation_slot(signal->slot(),
										 [this, lease, signal](std::exception_ptr ex)
										 {
											 if (ex)
											 {
												 // Reached only if the catch in RunLease itself threw; it is a failure,
												 // not a cancel.
												 DecideUndecided(lease->members, Outcome::Disconnected,
																 ReportOf(ArticleOutcome::Failed, Error::LocalFailure));
											 }
											 PostControl([this, lease, signal] { FinishLease(lease, signal); });
										 }));
	}
	catch (...)
	{
		// Not started: drop the Stop() entry, otherwise Stop() would wait for it forever.
		std::lock_guard<std::mutex> lock(m_mutex);
		m_running.Erase(signal.get());
		m_running.NotifyDone();
		throw;
	}
	return true;
}

Awaitable<void> NntpComponent::RunLease(std::shared_ptr<LeaseState> lease,
										std::shared_ptr<asio::cancellation_signal> signal)
{
	// A lease starts with no article, so a stop before its attempt leaves nothing to settle.
	if (m_stopped.load(std::memory_order_acquire))
	{
		co_return;
	}

	try
	{
		co_await m_attempt.Run(*lease);
	}
	catch (...)
	{
		// The session state is unknown after an exception, so it is discarded; Disconnected counts as an article
		// failure.
		lease->slot.connection->Discard();
		const ArticleReport report = ReportForException(std::current_exception());
		if (report.IsCanceled())
		{
			// A lease can span several files; cancel only the articles of files that were cancelled (or all on
			// Stop), and requeue the rest without charging them.
			DecideCanceled(*lease, report);
		}
		else
		{
			DecideUndecided(lease->members, Outcome::Disconnected, report);
		}
	}
	FinishUnsettled(*lease);
}

void NntpComponent::FinishLease(const std::shared_ptr<LeaseState>& lease,
								const std::shared_ptr<asio::cancellation_signal>& signal)
{
	LeaseRegistry::Scoped unregister{m_mutex, m_running, signal.get()}; // after Complete, so Stop() waits until the completion has run
	{
		// Complete returns the connection; until Unregister the lease must not count as a dial without an article.
		std::lock_guard<std::mutex> lock(m_mutex);
		if (Running* running = m_running.Find(signal.get()))
		{
			running->finishing = true;
		}
	}
	const bool claimed = lease->claimed;
	Complete(lease->serverId, std::move(lease->slot), lease->reservation);
	// A lease that claimed nothing may have been refused by the server the dispatcher chose: an immediate pump would
	// choose it again. The retry timer breaks that loop; a lease that served articles pumps at once.
	if (claimed)
	{
		Pump();
	}
	else
	{
		ArmRetry(RETRY_DELAY);
	}
}

void NntpComponent::DecideCanceled(LeaseState& lease, const ArticleReport& report)
{
	std::lock_guard<std::mutex> lock(m_mutex);
	for (Member& member : lease.members)
	{
		if (member.decided)
		{
			continue;
		}
		member.decided = true;
		if (m_stopped.load(std::memory_order_acquire) || CancelledLocked(member.pending))
		{
			member.outcome = Outcome::Disconnected;
			member.report = report;
		}
		else
		{
			member.outcome = Outcome::NotAttempted;
			member.report = ArticleReport{};
		}
	}
}

void NntpComponent::FinishFront(LeaseState& lease)
{
	Member member = std::move(lease.members.front());
	lease.members.pop_front();
	if (FinishArticle(lease, std::move(member)))
	{
		// An idle server with no lease waiting may now take the requeued article: the pump must look again at once.
		PostControl([this] { Pump(); });
	}
}

void NntpComponent::FinishUnsettled(LeaseState& lease)
{
	// Reverse, so the requeued articles keep their order at the front of the queue.
	while (!lease.members.empty())
	{
		Member member = std::move(lease.members.back());
		lease.members.pop_back();
		FinishArticle(lease, std::move(member));
	}
}

bool NntpComponent::FinishArticle(LeaseState& lease, Member member)
{
	const int serverId = lease.serverId;
	try
	{
		Step next = Step::Retry;
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			if (Running* running = m_running.Find(lease.key))
			{
				running->UntrackFile(member.pending.job.fileId);
			}
			const int levelBefore = member.pending.task.level;
			next = m_dispatcher.Settle(member.pending.task, serverId, member.outcome, Now());
			if (member.pending.task.level > levelBefore)
			{
				detail("Article %s @ all level %i servers failed, increasing level",
					   member.pending.job.messageId.c_str(), levelBefore);
			}
			// Only completed bodies measure the server; a failed or canceled request says nothing about its load.
			if (member.outcome == Outcome::Finished)
			{
				m_pipelining.RecordWire(serverId, SteadyMs() / 1000, member.report.wire);
			}
		}

		// A cancel asked for by the owner (CancelFile or Stop) is reported, never retried on another server.
		// The error is checked too: a cancel during connect or GROUP sets only report.error.
		const bool canceled = member.report.IsCanceled();
		const bool publishes = next == Step::Finished || next == Step::Failed || canceled;
		if (!publishes)
		{
			Requeue(std::move(member.pending));
			return true;
		}
		ArticleReport reported = member.report;
		if (next == Step::Failed && !canceled)
		{
			detail("Article %s @ all servers failed", member.pending.job.messageId.c_str());
		}
		if (canceled)
		{
			reported.outcome = ArticleOutcome::Canceled;
			reported.error = Error::Canceled;
		}
		ArticleResult result = MakeResult(member.pending.job, serverId, reported);
		// A network success is published once the disk has settled it: a write that fails later is a failure.
		if (next == Step::Finished && member.settle)
		{
			member.settle->Hold(std::move(result), m_completions);
		}
		else
		{
			m_completions.Push(std::move(result));
		}
		return false;
	}
	catch (const std::bad_alloc&)
	{
		// Publishing is the last step of every branch above, so nothing is published twice. The article is reported
		// as an out-of-memory failure, which the owner queues again.
		// shortcut: a second out-of-memory while building this result loses the article;
		// upgrade with a preallocated result.
		try
		{
			ArticleResult result = MakeResult(member.pending.job, serverId,
											  ReportOf(ArticleOutcome::Failed, Error::ResourceExhausted));
			result.triedServers = std::move(member.pending.task.failedServers);
			m_completions.Push(std::move(result));
		}
		catch (...)
		{
		}
		return false;
	}
}

// Returns the connection of a lease. The session is kept idle only when it is still open and its server is
// configured; the dispatcher counts the session as live under the same rule.
void NntpComponent::Complete(int serverId, Slot slot, Reservation reservation)
{
	bool enteredIdle = false;
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		// The connection says whether the session survived the attempt; a dropped session is not counted as live.
		const bool sessionLive = slot.connection->IsOpen();
		// Only an open session of a configured server is kept idle, and never more than its maximum. A closed one must
		// not be reused: the dispatcher counts only open idle sessions, so a dial from it would skip the server's gate.
		const auto config = m_serverConfigs.find(serverId);
		// A Pipelined server that refused is blocked until reload: its connections are closed, not parked.
		const bool blocked = config != m_serverConfigs.end() && config->second.pipelining == PipelineMode::Pipelined &&
			m_pipelining.IsRejected(serverId);
		const bool keptIdle = sessionLive && config != m_serverConfigs.end() && !blocked &&
			m_idle.Count(serverId) < static_cast<size_t>(config->second.maxConnections);
		m_dispatcher.ReleaseConnection(reservation, serverId, keptIdle);
		if (keptIdle)
		{
			m_idle.Park(serverId, std::move(slot), std::chrono::steady_clock::now());
			enteredIdle = true;
		}
		else
		{
			CloseSession(std::move(slot));
		}
	}
	if (enteredIdle && !m_idleSweepArmed)
	{
		ArmIdleSweep(m_idleHold);
	}
}

// Starts a lease on an open idle or a new connection. It holds no article: ArticleAttempt claims one once the
// connection is open, so a dial that never completes holds nothing from the queue.
bool NntpComponent::Dial(const Reservation& reservation, int serverId)
{
	std::optional<Slot> slot;
	bool started = false;
	try
	{
		slot = TakeSlot(serverId);
		started = StartLease(serverId, *slot, reservation);
	}
	catch (const std::bad_alloc&)
	{
		// No article is involved: only the connection reservation goes back.
		AbortLease(serverId, reservation);
		return false;
	}
	if (!started)
	{
		Complete(serverId, std::move(*slot), reservation);
	}
	return true;
}

// Appends the next queued article this lease may serve to its members. A bad_alloc leaves the article queued.
bool NntpComponent::ClaimArticle(LeaseState& lease)
{
	bool claimed = false;
	try
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		claimed = ClaimLocked(lease);
	}
	catch (const std::bad_alloc&)
	{
		claimed = false;
	}
	if (claimed)
	{
		NotifyProgress();
	}
	return claimed;
}

// After the first article, later articles must be of the group the connection selected, because one session
// serves one group.
bool NntpComponent::ClaimLocked(LeaseState& lease)
{
	if (m_stopped)
	{
		return false;
	}
	const int serverId = lease.serverId;
	Running* running = m_running.Find(lease.key);
	const bool started = running != nullptr && running->kind == LeaseKind::Article;
	// shortcut: the search walks the whole queue under m_mutex on every claim; upgrade to a per-file count in
	// ArticleQueue when a measurement shows it on long queues of other files
	const auto head = m_claims.FindFor(lease, running, Now());
	if (head == m_queue.end())
	{
		return false;
	}

	FollowPipelineLocked(serverId, lease.slot.connection->Pipeline());
	// The slot is reserved before the article leaves the queue, so a bad_alloc leaves it queued.
	lease.members.emplace_back();
	if (running != nullptr)
	{
		running->TrackFile(head->job.fileId);
	}
	lease.members.back().pending = std::move(*head);
	m_queue.Erase(head);
	lease.claimed = true;
	if (running != nullptr && !started)
	{
		running->kind = LeaseKind::Article;
	}
	return true;
}

// A dial that was refused or timed out paces the server, and an owner's cancel says nothing about the server. The
// article is not touched: a refused or unreachable server is not a verdict on it, so it stays queued for a server
// that answers. Only the server's answer to the article itself fails it.
void NntpComponent::DialRefused(LeaseState& lease, const SessionOutcome& outcome)
{
	if (outcome.error == Error::Canceled)
	{
		return;
	}
	ReportConnectFailure(m_outages, m_retryInterval, lease.connect, outcome);
	std::lock_guard<std::mutex> lock(m_mutex);
	m_dispatcher.DialFailed(lease.serverId, Now());
	m_sessionStarts.Started(lease.serverId, SteadyMs());
	lease.reservation.probing = false;
}

void NntpComponent::Requeue(Pending&& pending)
{
	std::unique_lock<std::mutex> lock(m_mutex);
	if (!m_stopped && !CancelledLocked(pending))
	{
		debug("Article %s of file %lld returned to queue", pending.job.messageId.c_str(), (long long)pending.job.fileId);
		m_queue.PushFront(std::move(pending));
		return;
	}
	lock.unlock();
	m_completions.Push(MakeResult(pending.job, 0, CanceledReport()));
}

// Requeue checks each job that returns to the queue, and Submit takes a position after every recorded cancel. So no
// job of a canceled file waits in the queue, and ClaimLocked needs no check of its own.
bool NntpComponent::CancelledLocked(const Pending& pending) const
{
	const auto cancelled = m_cancelledThrough.find(pending.job.fileId);
	return cancelled != m_cancelledThrough.end() && pending.submitSeq <= cancelled->second;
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
	m_retryTimer.expires_after(delay);
	m_retryTimer.async_wait(
		[this, ticket = std::move(*gate)](const boost::system::error_code& ec)
		{
			if (!ec)
			{
				Pump();
			}
		});
}

void NntpComponent::ArmIdleSweep(std::chrono::steady_clock::duration delay)
{
	auto gate = m_controlWork.Enter();
	if (m_timersCancelled || !gate)
	{
		return;
	}
	m_idleSweepArmed = true;
	m_idleTimer.expires_after(delay);
	m_idleTimer.async_wait(
		[this, ticket = std::move(*gate)](const boost::system::error_code& ec)
		{
			if (!ec)
			{
				SweepIdle();
			}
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
	std::lock_guard<std::mutex> lock(m_progressMutex);
	m_onProgress = std::move(listener);
}

// Under m_progressMutex, so once SetProgressListener({}) returns no call is in progress or will start.
void NntpComponent::NotifyProgress() noexcept
{
	std::lock_guard<std::mutex> lock(m_progressMutex);
	if (m_onProgress)
	{
		m_onProgress();
	}
}

// Closes every idle slot unused for idleHold and re-arms for the oldest remaining one.
void NntpComponent::SweepIdle()
{
	m_idleSweepArmed = false;
	const auto now = std::chrono::steady_clock::now();
	std::optional<std::chrono::steady_clock::time_point> nextDue;
	std::lock_guard<std::mutex> lock(m_mutex);
	for (IdlePool::Expired& expired : m_idle.ExtractExpired(now, m_idleHold, nextDue))
	{
		CloseIdle(expired.serverId, std::move(expired.slot));
	}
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
		CloseIdle(serverId, std::move(*idle));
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
	return Slot{std::make_unique<ConnectionSlot>(LimitsFor(ModeOf(serverId))), m_executors.Next()};
}

PipelineMode NntpComponent::ModeOf(int serverId)
{
	std::lock_guard<std::mutex> lock(m_mutex);
	const auto config = m_serverConfigs.find(serverId);
	return config == m_serverConfigs.end() ? PipelineMode::Auto : config->second.pipelining;
}

std::optional<PipelineMode> NntpComponent::PipeliningRefused(int serverId)
{
	std::lock_guard<std::mutex> lock(m_mutex);
	// One refused fetch can be a transient 500; only a second one with no accepted fetch in between pins the server.
	if (!m_pipelining.Refuse(serverId))
	{
		return std::nullopt;
	}
	const auto config = m_serverConfigs.find(serverId);
	const PipelineMode mode = config == m_serverConfigs.end() ? PipelineMode::Auto : config->second.pipelining;
	if (mode == PipelineMode::Pipelined)
	{
		m_dispatcher.Deactivate(serverId);
	}
	return mode;
}

void NntpComponent::PipeliningAccepted(int serverId)
{
	std::lock_guard<std::mutex> lock(m_mutex);
	m_pipelining.Accept(serverId);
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
	std::unique_lock<std::mutex> lock(m_mutex);
	if (m_stopped) return; // idempotent: the destructor repeats the runtime's Stop()
	m_stopped = true;
	m_running.CancelAll();
	m_running.WaitEmpty(lock);
	std::deque<Pending> queued = m_queue.TakeAll();
	lock.unlock();

	// No lease or check runs any more. The timers are cancelled on their executor; each idle session leaves with a
	// QUIT on its own executor. Waiting for the futures keeps the sessions from outliving the members they use.
	// Then the gate waits for the handlers still queued on the control executor, which the caller keeps running.
	std::vector<std::future<void>> quits = asio::dispatch(m_control, asio::use_future(
									   [this]
									   {
										   m_timersCancelled = true;
										   m_retryTimer.cancel();
										   m_idleTimer.cancel();
										   std::vector<std::future<void>> sessions;
										   try
										   {
											   for (NntpSlot& slot : m_idle.DrainAll())
											   {
												   sessions.push_back(asio::co_spawn(
													   slot.executor, QuitIdleSession(std::move(slot.connection)),
													   asio::use_future));
											   }
										   }
										   catch (...)
										   {
											   // Stop() is noexcept: a session that cannot be spawned is destroyed with the idle pool, as before.
										   }
										   return sessions;
									   }))
								   .get();
	// A session that never starts (its executor already stopped) must not hold Stop(); the bound leaves room for the
	// QUIT deadline, and a late session touches only its own connection.
	const auto quitsDeadline = std::chrono::steady_clock::now() + QUIT_TIMEOUT * 2;
	for (std::future<void>& quit : quits)
	{
		quit.wait_until(quitsDeadline);
	}
	m_controlWork.CloseAndWait();

	try
	{
		for (const auto& pending : queued)
		{
			m_completions.Push(MakeResult(pending.job, 0, CanceledReport()));
		}
	}
	catch (const std::bad_alloc&)
	{
		// shortcut: on bad_alloc during Stop the queued jobs get no result; the owner cancels its files before
		// stopping, so none is awaited.
	}
}

} // namespace network::nntp
