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
#include <deque>
#include <new>

#include "ArticleAttempt.h"
#include "ArticleFetcher.h"
#include "Log.h"
#include "SessionProbe.h"

namespace network::nntp
{

namespace
{

// One line per new cause of an outage, not one per retry.
void ReportRecovery(ServerOutageLog& outages, const ServerCheck& server)
{
	const auto ended = outages.RecordSuccess(server.name, ServerOutageLog::Clock::now());
	if (!ended)
	{
		return;
	}
	info("Server %s (%s) is reachable again after %lld sec, %d failed attempts", server.name.c_str(),
		 server.host.c_str(), (long long)std::chrono::duration_cast<std::chrono::seconds>(ended->length).count(),
		 ended->failures);
}

void LogPipelineDepth(const std::string& serverName, size_t from, size_t to)
{
	if (from != to)
	{
		detail("Pipeline depth on %s changed from %zu to %zu", serverName.c_str(), from, to);
	}
}

// Logged once per server, by the first refusal after each SetServers. Auto goes on one request at a time; Pipelined
// blocks the server until the configuration is reloaded, so the error says what to change.
void LogPipeliningRejected(const std::string& serverName, PipelineMode mode)
{
	if (mode == PipelineMode::Pipelined)
	{
		error("Server %s rejects request pipelining but its Mode is pipelined, so it is not used: set Mode to auto or "
			  "fix the server, then reload the configuration",
			  serverName.c_str());
		return;
	}
	info("Server %s rejects pipelined BODY requests: downloading one request at a time", serverName.c_str());
}

// Runs a settled article's close without the fetch's cancellation slot, so a cancel cannot leave its output half
// closed. The cancel is not lost: it stays on the attempt and reaches the fetch's next await.
Awaitable<void> CloseUninterrupted(ArticleSink& sink, bool success)
{
	co_await sink.Close(success);
}

// Closes the sinks of the articles that did not settle: their output is discarded. Returns the first failure.
Awaitable<std::exception_ptr> CloseUnsettled(std::deque<Member>& members)
{
	std::exception_ptr failure;
	for (Member& member : members)
	{
		if (!member.sink)
		{
			continue;
		}
		try
		{
			co_await member.sink->Close(false);
		}
		catch (...)
		{
			if (!failure)
			{
				failure = std::current_exception();
			}
		}
	}
	co_return failure;
}

} // namespace

ArticleAttempt::ArticleAttempt(AttemptDeps deps) : m_deps(std::move(deps)) {}

// The article the session sends next: a claimed article that has no sink yet, otherwise one more claim. The sink is
// created here, so an article claimed for a group that never got selected has none to close.
std::optional<NextArticle> ArticleAttempt::PullArticle(LeaseState& lease)
{
	if (lease.pipelineRefused)
	{
		return std::nullopt;
	}
	auto unsent = std::ranges::find_if(lease.members, [](const Member& member) { return member.sink == nullptr; });
	if (unsent == lease.members.end())
	{
		if (!m_deps.hooks.claim(lease))
		{
			return std::nullopt;
		}
		unsent = std::prev(lease.members.end());
	}
	Member& member = *unsent;
	const ArticleJob& job = member.pending.job;
	// Per article: a detail line would take the global log mutex on every download.
	debug("Downloading %s @ %s", job.messageId.c_str(), lease.connect.name.c_str());
	member.sink = m_deps.sinkFactory(job);
	member.settle = std::make_shared<ArticleSettle>();
	member.sink->OnSettled([settle = member.settle](bool written) { settle->Settle(written); });
	return NextArticle{ArticleRequest{job.messageId, 0, ArticleExpectation{job.encodedBytes, job.written.get(),
																		  job.maxFileSize}},
					   member.sink.get()};
}

// The server decided the oldest article. Its sink is closed before the article is published or requeued, so a
// published result never precedes the output's close.
Awaitable<void> ArticleAttempt::SettleFront(LeaseState& lease, ArticleReport report)
{
	lease.pipelineRefused = lease.pipelineRefused || report.error == network::Error::NntpUnknownCommand;
	Member& member = lease.members.front();
	const Outcome outcome = ClassifyReport(report);
	const auto executor = co_await asio::this_coro::executor;
	co_await asio::co_spawn(executor, CloseUninterrupted(*member.sink, outcome == Outcome::Finished),
							asio::bind_cancellation_slot(asio::cancellation_slot{}, asio::use_awaitable));
	member.report = std::move(report);
	member.outcome = outcome;
	member.decided = true;
	m_deps.hooks.finish(lease);
}

Awaitable<void> ArticleAttempt::Run(LeaseState& lease)
{
	const ServerCheck& server = lease.connect;
	NntpSlot& slot = lease.slot;
	const int serverId = lease.serverId;
	ConnectionSlot& connection = *slot.connection;
	// A session idle this long may have been closed by the server. A failed probe drops it before any article is
	// handed over, so the loss is not charged to an article: the lease dials a new session below.
	if (connection.IsOpen() && std::chrono::steady_clock::now() - slot.idleSince >= m_deps.idleProbeAfter &&
		!(co_await SessionAlive(connection.Client())))
	{
		connection.Discard();
		// The re-dial is a dial like any other: the gate and the session spacing count it as started, and its outcome
		// settles the probe the same way.
		m_deps.hooks.redialStarted(lease);
	}
	// A session open now was opened before this lease, unless the probe above dropped it and the lease dialed again.
	const bool reused = connection.IsOpen();
	if (!connection.IsOpen())
	{
		auto connector = m_deps.connectors->Make(server, slot.executor);
		if (connector.has_error())
		{
			m_deps.hooks.dialRefused(lease, SessionOutcome{Phase::Connect, connector.error()});
			co_return;
		}
		if (auto outcome =
				co_await connection.Open(*connector.value(), server.username, server.password, DialBudget(server));
			!outcome.Ok())
		{
			m_deps.hooks.dialRefused(lease, outcome);
			co_return;
		}
		detail("Connected to %s (%s:%d)", server.name.c_str(), server.host.c_str(), server.port);
		// Only a dial the gate was told about has a probe. A lease that finds its slot closed dials without one.
		m_deps.hooks.probeEnded(lease, true);
		// The success shortens the server's wait: the pump must see it now, not when this lease ends.
		m_deps.hooks.postPump();
		ReportRecovery(m_deps.outages, server);
	}
	else if (lease.reservation.probing)
	{
		// The connection was open already, so this lease dials nothing and the probe it started ends here.
		m_deps.hooks.probeEnded(lease, false);
	}
	// A dial lease holds no article until its connection is open: the first article is taken now, from the queue.
	if (!m_deps.hooks.claim(lease))
	{
		co_return;
	}

	// The session shares one group, so a missing group is missing for every article of it. GROUP is a command of its
	// own: once it is sent, the BODY behind it is no longer the session's first command.
	const std::string_view group = lease.members.front().pending.job.group;
	const bool groupSent = connection.Group() != group;
	bool lostBeforeGroup = false;
	if (auto joined = co_await connection.EnsureGroup(group, &lostBeforeGroup); joined.has_error())
	{
		// 411 keeps the session; any other error has already discarded it.
		if (joined.error() == Error::NntpNoSuchGroup)
		{
			// The lease holds one article here: the claim precedes the group, and PullArticle has not run yet.
			DecideUndecided(lease.members, Outcome::NotFound, ReportOf(ArticleOutcome::NotFound, joined.error()));
		}
		else if (reused && lostBeforeGroup)
		{
			// The reused session was dropped before its first command was answered: no article was attempted.
			DecideUndecided(lease.members, Outcome::NotAttempted, ReportOf(ArticleOutcome::Failed, joined.error()));
		}
		else
		{
			DecideUndecided(lease.members, Outcome::Disconnected, ReportOf(ArticleOutcome::Failed, joined.error()));
		}
		co_return;
	}

	// A cancelled fetch can end with an exception; the sinks of the unsettled articles must still be closed.
	const size_t windowBefore = connection.Pipeline().Window();
	FetchResult fetched;
	std::exception_ptr failure;
	try
	{
		fetched = co_await FetchArticles(
			connection.Client(), connection.Decoder(), connection.Pipeline(),
			FetchOptions{.crcCheck = m_deps.crcCheck,
						 .rawMode = m_deps.rawArticle,
						 .articleDeadline = m_deps.articleTimeout,
						 .statusBudget = [this, serverId] { return m_deps.statusLatency.Budget(serverId); },
						 .onStatusWait = [this, serverId](std::chrono::milliseconds wait)
						 { m_deps.statusLatency.Observe(serverId, wait); },
						 .rateLimiter = &m_deps.rateLimiter,
						 .onBodyBytes = m_deps.onBodyBytes,
						 .next = [this, &lease] { return PullArticle(lease); },
						 .settled = [this, &lease](ArticleReport&& report)
						 { return SettleFront(lease, std::move(report)); },
						 .reusedSession = reused && !groupSent});
	}
	catch (...)
	{
		failure = std::current_exception();
	}
	LogPipelineDepth(server.name, windowBefore, connection.Pipeline().Window());
	if (fetched.pipeliningRejected)
	{
		// A refusal that cannot be recorded is recorded by the next one; a throw here would skip the failure handling below.
		try
		{
			if (const std::optional<PipelineMode> mode = m_deps.hooks.pipeliningRefused(serverId))
			{
				LogPipeliningRejected(server.name, *mode);
			}
		}
		catch (const std::bad_alloc&)
		{
		}
	}
	else if (fetched.pipelinedCompleted > 0)
	{
		m_deps.hooks.pipeliningAccepted(serverId);
	}
	// Cancellation is disabled from here: the unsettled sinks must be closed to discard their output, and a cancel
	// must not skip them. The settled sinks were closed in SettleFront. Nothing cancellable awaits after this point.
	co_await asio::this_coro::reset_cancellation_state(asio::disable_cancellation());
	if (failure)
	{
		// The attempt's own failure is the one reported: a failure while closing is dropped.
		co_await CloseUnsettled(lease.members);
		std::rethrow_exception(failure);
	}

	if (fetched.error != Error::None)
	{
		connection.Discard();
	}
	if (fetched.error == Error::Timeout)
	{
		error("Cancelling hanging download of %zu article(s) @ %s", lease.members.size(), server.name.c_str());
	}
	// The sinks close before the articles are decided: an exception while closing leaves them undecided.
	if (const std::exception_ptr closeFailure = co_await CloseUnsettled(lease.members))
	{
		std::rethrow_exception(closeFailure);
	}
	// The session's error decides the articles it left unsettled: the first is charged, the rest were never attempted.
	if (fetched.idleLost)
	{
		DecideUndecided(lease.members, Outcome::NotAttempted, ArticleReport{});
	}
	else
	{
		ArticleReport undecided = ReportOf(ArticleOutcome::Pending, fetched.error);
		undecided.reply = fetched.reply;
		if (undecided.IsCanceled())
		{
			m_deps.hooks.canceled(lease, undecided);
		}
		else
		{
			DecideUndecided(lease.members, Outcome::Disconnected, undecided);
		}
	}
}

} // namespace network::nntp
