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

#include "ArticleAttempt.h"
#include "ArticleFetcher.h"
#include "Log.h"
#include "OutageReport.h"
#include "SessionProbe.h"

namespace network::nntp
{

namespace
{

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

} // namespace

ArticleAttempt::ArticleAttempt(AttemptHost& host, AttemptDeps deps) : m_host(host), m_deps(std::move(deps)) {}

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
		if (!m_host.Claim(lease))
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

// Bytes read since the last call belong to the oldest article, as far as the article's own volume goes.
void ArticleAttempt::CountReceived(LeaseState& lease)
{
	if (!lease.slot.connection->IsOpen())
	{
		return;
	}
	const size_t bytes = lease.slot.connection->Client().Buffer().TakeReceived();
	if (bytes == 0)
	{
		return;
	}
	if (!lease.members.empty())
	{
		lease.members.front().pending.wireBytes += static_cast<int64_t>(bytes);
	}
	if (m_deps.onServerBytes)
	{
		m_deps.onServerBytes(lease.serverId, bytes);
	}
}

// The server decided the oldest article. Its sink is closed before the article is published or requeued, so a
// published result never precedes the output's close.
Awaitable<void> ArticleAttempt::SettleFront(LeaseState& lease, ArticleReport report)
{
	lease.pipelineRefused = lease.pipelineRefused || report.error == network::Error::NntpUnknownCommand;
	CountReceived(lease);
	Member& member = lease.members.front();
	const Outcome outcome = ClassifyReport(report);
	const auto executor = co_await asio::this_coro::executor;
	co_await asio::co_spawn(executor, CloseUninterrupted(*member.sink, outcome == Outcome::Finished),
							asio::bind_cancellation_slot(asio::cancellation_slot{}, asio::use_awaitable));
	member.report = std::move(report);
	member.outcome = outcome;
	member.decided = true;
	m_host.Finish(lease);
}

// Probes the parked session or dials a new one. False when the lease has nothing left to run: the dial was refused.
Awaitable<bool> ArticleAttempt::OpenSession(LeaseState& lease, bool& reused)
{
	const ServerCheck& server = lease.connect;
	NntpSlot& slot = lease.slot;
	ConnectionSlot& connection = *slot.connection;
	// A session idle this long may have been closed by the server. A failed probe drops it before any article is
	// handed over, so the loss is not charged to an article: the lease dials a new session below.
	if (connection.IsOpen() && std::chrono::steady_clock::now() - slot.idleSince >= m_deps.idleProbeAfter &&
		!(co_await SessionAlive(connection.Client())))
	{
		connection.Discard();
		// The re-dial is a dial like any other: the gate and the session spacing count it as started, and its outcome
		// settles the probe the same way.
		m_host.RedialStarted(lease);
	}
	// A session open now was opened before this lease, unless the probe above dropped it and the lease dialed again.
	reused = connection.IsOpen();
	if (!reused)
	{
		auto connector = m_deps.connectors->Make(server, slot.executor);
		if (connector.has_error())
		{
			m_host.DialRefused(lease, SessionOutcome{Phase::Connect, connector.error()});
			co_return false;
		}
		if (auto outcome =
				co_await connection.Open(*connector.value(), server.username, server.password, DialBudget(server));
			!outcome.Ok())
		{
			m_host.DialRefused(lease, outcome);
			co_return false;
		}
		detail("Connected to %s (%s:%d)", server.name.c_str(), server.host.c_str(), server.port);
		// Only a dial the gate was told about has a probe. A lease that finds its slot closed dials without one.
		m_host.ProbeEnded(lease, true);
		// The success shortens the server's wait: the pump must see it now, not when this lease ends.
		m_host.PostPump();
		ReportRecovery(m_deps.outages, server);
	}
	else if (lease.reservation.probing)
	{
		// The connection was open already, so this lease dials nothing and the probe it started ends here.
		m_host.ProbeEnded(lease, false);
	}
	co_return true;
}

// The session was open and logged in before the article was claimed, so a drop may be the article's fault.
static Outcome FaultOutcome(Error error) noexcept
{
	return IsSessionDrop(error) ? Outcome::SessionDropped : Outcome::ServerFault;
}

// The file's groups are tried in order until the server has one; without any of them it has none of the articles.
// GROUP is a command of its own: once it is sent, the BODY behind it is no longer the session's first command. False
// when no group could be selected and the claimed article is decided.
Awaitable<bool> ArticleAttempt::JoinGroup(LeaseState& lease, bool reused, bool& groupSent)
{
	ConnectionSlot& connection = *lease.slot.connection;
	const std::vector<std::string>& groups = lease.members.front().pending.job.groups;
	if (!lease.connect.joinGroup || groups.empty() ||
		std::ranges::find(groups, connection.Group()) != groups.end())
	{
		co_return true;
	}
	ConnectionSlot::GroupJoin joined;
	bool idleLoss = false;
	for (const std::string& group : groups)
	{
		const bool firstCommand = !groupSent;
		groupSent = true;
		joined = co_await connection.EnsureGroup(group);
		if (joined.error == Error::None)
		{
			co_return true;
		}
		idleLoss = reused && firstCommand && joined.lostBeforeReply;
		// 411 keeps the session, so the next group can be asked; any other error has already discarded it.
		if (joined.error != Error::NntpNoSuchGroup)
		{
			break;
		}
	}
	if (joined.error == Error::NntpNoSuchGroup)
	{
		// The lease holds one article here: the claim precedes the group, and PullArticle has not run yet.
		DecideUndecided(lease.members, Outcome::NotFound, ReportOf(ArticleOutcome::NotFound, joined.error));
	}
	else if (idleLoss)
	{
		// The reused session was dropped before its first command was answered: no article was attempted.
		DecideUndecided(lease.members, Outcome::NotAttempted, ReportOf(ArticleOutcome::Failed, joined.error));
	}
	else if (IsServerFault(joined.error))
	{
		DecideUndecided(lease.members, FaultOutcome(joined.error), ReportOf(ArticleOutcome::Failed, joined.error));
		m_host.ServerFailed(lease, joined.error, {});
	}
	else
	{
		DecideUndecided(lease.members, Outcome::Disconnected, ReportOf(ArticleOutcome::Failed, joined.error));
	}
	co_return false;
}

Awaitable<FetchResult> ArticleAttempt::Fetch(LeaseState& lease, bool reusedSession)
{
	const ServerCheck& server = lease.connect;
	const int serverId = lease.serverId;
	ConnectionSlot& connection = *lease.slot.connection;
	const size_t windowBefore = connection.Pipeline().Window();
	FetchResult fetched = co_await FetchArticles(
		connection.Client(), connection.Decoder(), connection.Pipeline(),
		FetchOptions{.rateLimiter = &m_deps.rateLimiter,
					 .onBodyBytes = m_deps.onBodyBytes,
					 .next = [this, &lease] { return PullArticle(lease); },
					 .settled = [this, &lease](ArticleReport&& report)
					 { return SettleFront(lease, std::move(report)); },
					 .crcCheck = m_deps.crcCheck,
					 .rawMode = m_deps.rawArticle,
					 .useArticle = m_host.BodyUnsupported(serverId),
					 .reusedSession = reusedSession});

	LogPipelineDepth(server.name, windowBefore, connection.Pipeline().Window());
	// A refusal or rejection that cannot be recorded is recorded by the next one.
	if (fetched.pipeliningRejected)
	{
		try
		{
			if (const std::optional<PipelineMode> mode = m_host.PipeliningRefused(serverId))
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
		m_host.PipeliningAccepted(serverId);
	}
	if (fetched.bodyRejected)
	{
		try
		{
			if (m_host.BodyRejected(serverId))
			{
				info("Server %s does not support BODY: downloading with ARTICLE", server.name.c_str());
			}
		}
		catch (const std::bad_alloc&)
		{
		}
	}
	CountReceived(lease);
	if (fetched.error != Error::None)
	{
		connection.Discard();
	}
	if (fetched.error == Error::Timeout)
	{
		error("Cancelling hanging download of %zu article(s) @ %s", lease.members.size(), server.name.c_str());
	}
	co_return fetched;
}

// The sinks of the unsettled articles must be closed to discard their output; the settled ones were closed in
// SettleFront. Returns the first failure so every sink gets its close.
Awaitable<std::exception_ptr> ArticleAttempt::CloseUnsettledSinks(LeaseState& lease)
{
	std::exception_ptr closeFailure;
	for (Member& member : lease.members)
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
			if (!closeFailure)
			{
				closeFailure = std::current_exception();
			}
		}
	}
	co_return closeFailure;
}

// The session's error decides the articles it left unsettled: the first is charged, the rest were never attempted.
void ArticleAttempt::DecideRemaining(LeaseState& lease, const FetchResult& fetched)
{
	if (fetched.idleLost)
	{
		DecideUndecided(lease.members, Outcome::NotAttempted, ArticleReport{});
		return;
	}
	ArticleReport undecided = ReportOf(ArticleOutcome::Pending, fetched.error);
	undecided.reply = fetched.reply;
	if (undecided.IsCanceled())
	{
		m_host.Canceled(lease, undecided);
	}
	else if (fetched.serverFault)
	{
		undecided.outcome = ArticleOutcome::Failed;
		DecideUndecided(lease.members, FaultOutcome(fetched.error), undecided);
		m_host.ServerFailed(lease, fetched.error, fetched.reply);
	}
	else
	{
		DecideUndecided(lease.members, ClassifyReport(undecided), undecided);
	}
}

Awaitable<void> ArticleAttempt::Run(LeaseState& lease)
{
	bool reused = false;
	if (!co_await OpenSession(lease, reused))
	{
		co_return;
	}
	// A dial lease holds no article until its connection is open: the first article is taken now, from the queue.
	if (!m_host.Claim(lease))
	{
		co_return;
	}
	bool groupSent = false;
	if (!co_await JoinGroup(lease, reused, groupSent))
	{
		co_return;
	}

	// A cancelled fetch or a post-fetch bookkeeping failure can end with an exception; the sinks of the unsettled
	// articles must still be closed.
	FetchResult fetched;
	std::exception_ptr failure;
	try
	{
		fetched = co_await Fetch(lease, reused && !groupSent);
	}
	catch (...)
	{
		failure = std::current_exception();
	}
	CountReceived(lease);
	// Cancellation is disabled from here: a cancel must not skip the sink closes. Nothing cancellable awaits after.
	co_await asio::this_coro::reset_cancellation_state(asio::disable_cancellation());
	const std::exception_ptr closeFailure = co_await CloseUnsettledSinks(lease);
	// The attempt's own failure is the one reported: a failure while closing is dropped.
	if (failure)
	{
		std::rethrow_exception(failure);
	}
	if (closeFailure)
	{
		std::rethrow_exception(closeFailure);
	}
	DecideRemaining(lease, fetched);
}

} // namespace network::nntp
