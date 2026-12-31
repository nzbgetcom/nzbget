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

#include <algorithm>
#include <new>

#include "ArticleResults.h"
#include "GuardedCall.h"
#include "Log.h"
#include "NntpComponent.h"
#include "OutageReport.h"
#include "PipelineWindow.h"
#include "Reply.h"
#include "SessionProbe.h"

namespace network::nntp
{

// The leases of NntpComponent: dialing, claiming articles, settling them and returning the connection.

namespace
{

// Cancellation reaches a nested co_await as operation_aborted, which the transport rethrows; other operations report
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

} // namespace

// An open session was lost: the re-dial counts as a dial start for the gate. It is not a failed dial, so it adds no
// session spacing.
void NntpComponent::BeginRedial(LeaseState& lease)
{
	std::lock_guard<std::mutex> lock(m_mutex);
	m_dispatcher.DialStarted(lease.serverId, SteadyNowSeconds());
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
			m_dispatcher.DialSucceeded(lease.serverId, SteadyNowSeconds());
		}
		else
		{
			m_dispatcher.DialAbandoned(lease.serverId);
		}
	}
	lease.reservation.probing = false;
}

void NntpComponent::FollowPipelineLocked(const LeaseState& lease, const Running* running, PipelineWindow& pipeline)
{
	const int serverId = lease.serverId;
	// A Sequential server, or one that refused pipelining, holds every connection of it at one request at its next
	// claim, whatever the load says. A reload that lifts the pin lets the next claim restore the load's depth.
	const bool pinned = m_servers.OneRequestAtATime(serverId);
	pipeline.SetPinned(pinned);
	if (pinned)
	{
		pipeline.Follow(PipelineDepth{1});
		return;
	}
	const ServerConfig* config = m_servers.Find(serverId);
	if (!config)
	{
		return;
	}
	// Configured connections, never fewer than the leases and warm idle sessions that can claim at once.
	const size_t connections = PipelineConnections(static_cast<size_t>(config->maxConnections),
												   static_cast<size_t>(m_dispatcher.InUse(serverId)),
												   m_idle.Count(serverId));
	pipeline.SetLimit(PipelineConnectionCap(connections));
	const size_t target = pipeline.Depth();
	const size_t maxQueued = target * connections;
	// Claimed articles have left the queue but are still part of the server's tail; counting only waiting articles
	// shrinks the share on every claim and drains the window instead of keeping the remaining tail in flight.
	size_t claimed = 0;
	for (const auto& [key, entry] : m_running.Entries())
	{
		if (entry.serverId == serverId)
		{
			claimed += entry.fileIds.size();
		}
	}
	if (claimed >= maxQueued)
	{
		pipeline.Follow(PipelineDepth{target});
		return;
	}
	// Only articles this lease may serve count toward its tail, and counting can stop once the window is filled.
	const size_t queued = m_claims.CountFor(lease, running, SteadyNowSeconds(), maxQueued - claimed);
	const size_t remaining = claimed + queued;
	pipeline.Follow(PipelineDepth{remaining == 0 ? target : TailPipelineDepth(target, remaining, connections)});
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
		const ServerConfig* config = m_servers.Find(serverId);
		// A server removed by SetServers after Acquire has no config: the lease does not start.
		if (m_stopped || !config)
		{
			return false;
		}
		lease->connect = config->connect; // may throw bad_alloc before the registration below
		Running running{signal, slot.executor, LeaseKind::Dial, {}, false};
		running.serverId = serverId;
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
												 // not a cancel. FinishLease must still be posted.
												 RunGuarded("lease failure settlement",
															[&]
															{
																DecideUndecided(lease->members, Outcome::Disconnected,
																				ReportOf(ArticleOutcome::Failed,
																						 Error::LocalFailure));
															});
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
	LeaseRegistry::Scoped unregister{m_mutex, m_running,
									 signal.get()}; // after Complete, so Stop() waits until the completion has run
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
		// A stop still charges what it cancels: nothing resubmits those articles. A file cancel, a withdrawal or a
		// quota is the owner's or the server's limit, not a failure: the article keeps its retries and its servers.
		if (m_stopped.load(std::memory_order_acquire))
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
		bool canceled = false;
		bool givenUp = false;
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			if (Running* running = m_running.Find(lease.key))
			{
				running->UntrackFile(member.pending.job.fileId);
			}
			const size_t failedServers = member.pending.task.failedServers.size();
			next = m_dispatcher.Settle(member.pending.task, serverId, member.outcome, SteadyNowSeconds());
			// The server dropped the session too often for this article, so it is given up for it. That is a failed
			// attempt like any other.
			givenUp = member.outcome == Outcome::SessionDropped && member.pending.task.failedServers.size() > failedServers;
			const bool answered = member.outcome != Outcome::NotAttempted && member.outcome != Outcome::ServerFault &&
								  member.outcome != Outcome::SessionDropped &&
								  member.outcome != Outcome::ConnectionLimited;
			if ((answered || givenUp) && !member.report.IsCanceled())
			{
				member.pending.attempts.push_back({serverId, member.outcome == Outcome::Finished});
			}
			// A cancel asked for by the owner (CancelFile or Stop) is reported, never retried on another server.
			// The error is checked too: a cancel during connect or GROUP sets only report.error. A finished article
			// that was closed Ok stays Ok even when its cancel arrives during the close.
			canceled =
				member.report.IsCanceled() || (member.outcome != Outcome::Finished && CancelledLocked(member.pending));
		}

		if (givenUp && !canceled)
		{
			detail("Article %s @ %s: the server dropped the connection %i times and is not asked again for it",
				   member.pending.job.messageId.c_str(), lease.connect.name.c_str(), MAX_SESSION_DROPS);
		}
		const bool publishes = next == Step::Finished || next == Step::Failed || canceled;
		if (!publishes)
		{
			// After a dropped session the other articles go first: if this article is the reason, it must not take
			// every new session.
			Requeue(std::move(member.pending), member.outcome == Outcome::SessionDropped);
			return true;
		}
		if (next == Step::Failed && !canceled)
		{
			detail("Article %s @ all servers failed", member.pending.job.messageId.c_str());
		}
		ArticleResult result = canceled ? CanceledArticleResult(member.pending, serverId)
										: MakeArticleResult(member.pending, serverId, member.report);
		result.attempts = std::move(member.pending.attempts);
		// A network success is published once the disk has settled it: a write that fails later is a failure.
		if (next == Step::Finished && member.settle)
		{
			member.settle->Hold(std::move(result), m_completions);
		}
		else
		{
			m_completions->Push(std::move(result));
		}
		return false;
	}
	catch (const std::bad_alloc&)
	{
		// Publishing is the last step of every branch above, so nothing is published twice. The article is reported
		// as an out-of-memory failure, which the owner queues again.
		RunGuarded("out-of-memory result",
				   [&]
				   {
					   m_completions->Push(TakeResult(std::move(member.pending), serverId,
													  ReportOf(ArticleOutcome::Failed, Error::ResourceExhausted)));
				   });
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
		// Only an open session of a configured server in the current generation is kept idle, and never more than its
		// maximum. A closed one must not be reused: the dispatcher counts only open idle sessions, so a dial from it
		// would skip the server's gate. A stale-generation session is closed rather than parked under the new snapshot.
		const ServerConfig* config = m_servers.Find(serverId);
		// A blocked server's connections are closed, not parked.
		const bool keptIdle = sessionLive && config && m_dispatcher.IsCurrentGeneration(reservation.generation) &&
							  !m_servers.Blocked(serverId) &&
							  m_idle.Count(serverId) < static_cast<size_t>(config->maxConnections);
		m_dispatcher.ReleaseConnection(reservation, serverId, keptIdle);
		if (keptIdle)
		{
			m_idle.Park(serverId, std::move(slot), std::chrono::steady_clock::now());
			enteredIdle = true;
		}
		else
		{
			RunGuarded("close session", [&] { CloseSession(std::move(slot)); });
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
	std::vector<ArticleResult> canceled;
	try
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		claimed = ClaimLocked(lease, canceled);
	}
	catch (const std::bad_alloc&)
	{
		claimed = false;
	}
	// Canceled jobs already dropped from the queue are reported even if a later allocation failed.
	for (auto& result : canceled)
	{
		PushResultBestEffort(*m_completions, std::move(result));
	}
	if (claimed)
	{
		NotifyProgress();
	}
	return claimed;
}

// After the first article, a JoinGroup server takes only articles of the group the connection selected, because one
// session serves one group.
bool NntpComponent::ClaimLocked(LeaseState& lease, std::vector<ArticleResult>& canceled)
{
	if (m_stopped)
	{
		return false;
	}
	Running* running = m_running.Find(lease.key);
	const bool started = running != nullptr && running->kind == LeaseKind::Article;
	// shortcut: the search walks the whole queue under m_mutex on every claim; upgrade to a per-file count in
	// ArticleQueue when a measurement shows it on long queues of other files
	auto head = m_claims.FindFor(lease, running, SteadyNowSeconds());
	// A cancel raced with a requeue: report the canceled job and continue past it. The result is built before
	// the erase, so a throw leaves the job queued.
	while (head != m_queue.end() && CancelledLocked(*head))
	{
		canceled.push_back(CanceledArticleResult(*head));
		head = m_queue.Erase(head);
		head = m_claims.FindForFrom(lease, running, SteadyNowSeconds(), head);
	}
	if (head == m_queue.end())
	{
		return false;
	}

	FollowPipelineLocked(lease, running, lease.slot.connection->Pipeline());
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
// article is not charged: a refused or unreachable server is not a verdict on it, so it stays queued for a server
// that answers. Only the server's answer to the article itself fails it, and a desired server that cannot be reached
// fails its articles. A refused login hands them back uncharged instead, so they leave the queue until the server
// accepts dials again.
void NntpComponent::DialRefused(LeaseState& lease, const SessionOutcome& outcome)
{
	if (outcome.error == Error::Canceled)
	{
		return;
	}
	ReportConnectFailure(m_outages, m_retryInterval, lease.connect, outcome);
	std::vector<ArticleResult> failed;
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		m_dispatcher.DialFailed(lease.serverId, SteadyNowSeconds());
		m_sessionStarts.Started(lease.serverId, SteadyNowMs());
		lease.reservation.probing = false;
		// A connection limit is no verdict: other sessions serve, and the article stays queued.
		if (!IsConnectionLimitReply(OwnReply(outcome.code, outcome.text)))
		{
			const bool refusedLogin = outcome.phase == Phase::Authorize;
			const auto wanted = [&lease](const Pending& pending)
			{ return pending.job.desiredServerId == lease.serverId; };
			for (const Pending& pending : m_queue)
			{
				if (wanted(pending))
				{
					failed.push_back(refusedLogin ? CanceledArticleResult(pending, lease.serverId)
												  : MakeArticleResult(pending, lease.serverId,
																	  ReportOf(ArticleOutcome::Failed, outcome.error)));
				}
			}
			m_queue.EraseIf(wanted);
		}
	}
	for (ArticleResult& result : failed)
	{
		PushResultBestEffort(*m_completions, std::move(result));
	}
	if (!failed.empty())
	{
		NotifyProgress();
	}
}

void NntpComponent::ServerFailed(LeaseState& lease, Error error, const ServerReply& reply)
{
	ReportSessionFailure(m_outages, m_retryInterval, lease.connect.name, error, reply);
	std::lock_guard<std::mutex> lock(m_mutex);
	m_dispatcher.DialFailed(lease.serverId, SteadyNowSeconds());
}

// A canceled article that reaches the queue again is published as Canceled, never requeued.
void NntpComponent::Requeue(Pending&& pending, bool toEnd)
{
	{
		std::unique_lock<std::mutex> lock(m_mutex);
		if (!m_stopped && !CancelledLocked(pending))
		{
			debug("Article %s of file %lld returned to queue", pending.job.messageId.c_str(),
				  (long long)pending.job.fileId);
			if (toEnd)
			{
				m_queue.MoveToEnd(std::move(pending));
			}
			else
			{
				m_queue.PushFront(std::move(pending));
			}
			return;
		}
	}
	m_completions->Push(CanceledArticleResult(pending));
}

} // namespace network::nntp
