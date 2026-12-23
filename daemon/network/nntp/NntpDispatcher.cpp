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

#include "NntpDispatcher.h"

#include <algorithm>
#include <optional>
#include <ranges>
#include <vector>

namespace network::nntp
{

NntpDispatcher::NntpDispatcher(int64_t retryInterval, int articleRetries, int64_t outagePatience)
	: m_gate(retryInterval), m_articleRetries(std::max(articleRetries, 1)), m_outagePatience(outagePatience)
{
}

namespace
{

// Switching a server off keeps the waiting articles: one that lost its level moves up in Acquire, as when the last
// server of a level fails. Switching one on restarts them, because an article may have moved up past its level.
// The other servers' levels still count: normalization can move them when the switch changes the lowest level.
bool SameRouting(const ServerView& before, const ServerView& after)
{
	const bool levelKept = before.level == after.level || !after.active;
	const bool switchedOn = !before.active && after.active;
	return before.id == after.id && levelKept && !switchedOn && before.group == after.group &&
		before.optional == after.optional && before.retention == after.retention;
}

// The levels that have an active server. An article waiting on a level that loses its last server can never be served,
// so that change restarts the waiting articles even though no other server's routing moved.
std::vector<int> ActiveLevels(const std::vector<ServerView>& servers)
{
	auto active = servers | std::views::filter([](const ServerView& server) { return server.active; }) |
		std::views::transform([](const ServerView& server) { return server.level; });
	std::vector<int> levels(active.begin(), active.end());
	std::ranges::sort(levels);
	const auto duplicates = std::ranges::unique(levels);
	levels.erase(duplicates.begin(), duplicates.end());
	return levels;
}

}

void NntpDispatcher::SetServers(std::vector<ServerView> servers)
{
	NormalizeLevels(servers);
	// Connections still in use keep counting as busy, so a new snapshot cannot oversubscribe a server.
	for (ServerView& server : servers)
	{
		const auto old = std::find_if(m_servers.begin(), m_servers.end(),
									  [&server](const ServerView& view) { return view.id == server.id; });
		if (old == m_servers.end())
		{
			continue;
		}
		const auto leased = m_busy.find(server.id);
		const int busy = leased == m_busy.end() ? 0 : leased->second;
		server.freeConnections = std::max(0, server.connections - busy);
		server.freeConnected = std::min(old->freeConnected, server.freeConnections);
	}
	// Only a change of routing restarts the waiting articles: their retry state is valid while routing holds.
	const bool routingChanged =
		!std::ranges::equal(m_servers, servers, SameRouting) || ActiveLevels(m_servers) != ActiveLevels(servers);
	m_servers = std::move(servers);
	if (routingChanged)
	{
		m_generation++;
	}
}

void NntpDispatcher::SetPauseFlags(bool paused, bool tempPaused)
{
	m_admission.paused = paused;
	m_admission.tempPaused = tempPaused;
}

void NntpDispatcher::Deactivate(int serverId)
{
	if (ServerView* server = FindServer(std::span<ServerView>(m_servers), serverId))
	{
		server->active = false;
	}
}

void NntpDispatcher::Activate(int serverId)
{
	ServerView* server = FindServer(std::span<ServerView>(m_servers), serverId);
	if (server && !server->active && server->connections > 0 && !server->quotaBlocked)
	{
		server->active = true;
		// Switching on restarts the waiting articles, as SetServers does: one may have moved up past this server's level.
		m_generation++;
	}
}

void NntpDispatcher::SetAdmission(Admission admission)
{
	std::ranges::sort(admission.heldFiles);
	m_admission = std::move(admission);
}

ArticleTask NntpDispatcher::Begin(int64_t fileTime, int desiredServerId, bool force, bool extraPriority) const
{
	ArticleTask task;
	task.fileTime = fileTime;
	task.desiredServerId = desiredServerId;
	task.force = force;
	task.extraPriority = extraPriority;
	task.generation = m_generation;
	task.wantServerId = desiredServerId;
	task.remainedRetries = m_articleRetries;
	return task;
}

std::optional<int64_t> NntpDispatcher::NextDialAt(int64_t now) const
{
	std::optional<int64_t> next;
	for (const ServerView& server : m_servers)
	{
		if (!server.active || server.freeConnections == 0 || server.freeConnected > 0)
		{
			continue;
		}
		const std::optional<int64_t> at = m_gate.RetryAt(server.id, now);
		if (at && (!next || *at < *next))
		{
			next = at;
		}
	}
	return next;
}

Acquired NntpDispatcher::Acquire(ArticleTask& task, int64_t now, const std::function<bool(int)>& mayOpen)
{
	if (task.generation != m_generation)
	{
		// The server list changed since the task was begun: it starts over on the new list, but a server it already
		// failed on stays excluded, so a server switched back on is not tried again by the articles that failed on it.
		const int64_t fileId = task.fileId;
		const bool directRenameProbe = task.directRenameProbe;
		std::vector<int> failedServers = std::move(task.failedServers);
		task = Begin(task.fileTime, task.desiredServerId, task.force, task.extraPriority);
		task.fileId = fileId;
		task.directRenameProbe = directRenameProbe;
		task.failedServers = std::move(failedServers);
	}
	if (!Admitted(task))
	{
		return {Step::Retry};
	}

	// A desired server that is gone from the snapshot falls back to any server.
	// A wanted server that is switched off is gone for this article: it may go to any server, as with a removed one.
	// A quota-blocked one stays wanted: the article waits for it instead of substituting.
	const ServerView* want = EffectiveWant(task);
	if (!want)
	{
		task.wantServerId = 0;
	}
	RouteQuery query;
	query.now = now;
	query.fileTime = task.fileTime;
	if (want)
	{
		query.wantServerId = want->id;
	}
	query.failedServerIds = task.failedServers;
	const RouteDecision decision = DecideRoute(m_servers, m_gate, query, &m_candidates, mayOpen);
	if (decision.outcome != RouteOutcome::Found)
	{
		return {decision.outcome == RouteOutcome::Exhausted ? Step::Failed : Step::Wait};
	}

	ServerView& server =
		m_servers[m_candidates[std::uniform_int_distribution<size_t>(0, m_candidates.size() - 1)(m_random)]];
	// No idle session: this lease opens one, so it is a dial the gate paces.
	const bool dial = server.freeConnected == 0;
	if (dial)
	{
		m_gate.DialStarted(server.id, now);
	}
	server.freeConnections--;
	++m_busy[server.id];
	if (server.freeConnected > 0)
	{
		server.freeConnected--;
	}
	return {Step::Leased, server.id, Reservation{task.generation, task.desiredServerId, dial}};
}

bool NntpDispatcher::Join(ArticleTask& task, int serverId, int64_t now)
{
	if (!CanJoin(task, serverId, now))
	{
		return false;
	}
	if (!EffectiveWant(task))
	{
		task.wantServerId = 0;
	}
	return true;
}

bool NntpDispatcher::CanJoin(const ArticleTask& task, int serverId, int64_t now) const
{
	if (!Admitted(task))
	{
		return false;
	}
	const ServerView* want = EffectiveWant(task);
	RouteQuery query;
	query.now = now;
	query.fileTime = task.fileTime;
	if (want)
	{
		query.wantServerId = want->id;
	}
	query.failedServerIds = task.failedServers;
	query.joinServerId = serverId;
	return DecideRoute(m_servers, m_gate, query).outcome == RouteOutcome::Found;
}

void NntpDispatcher::ReleaseConnection(const Reservation& reservation, int serverId, bool sessionLive)
{
	if (reservation.probing)
	{
		m_gate.DialAbandoned(serverId);
	}
	if (const auto leased = m_busy.find(serverId); leased != m_busy.end() && leased->second > 0)
	{
		leased->second--;
	}
	// The connection goes back to the server even when the reservation belongs to an older snapshot;
	// otherwise the snapshot would keep counting it as busy forever.
	ServerView* server = Find(serverId);
	if (!server)
	{
		return;
	}
	// A server switched off since the lease began has no connections left to give back beyond its maximum.
	server->freeConnections = std::min(server->freeConnections + 1, server->connections);
	if (IsCurrentGeneration(reservation.generation) && sessionLive)
	{
		server->freeConnected++;
	}
}

bool NntpDispatcher::IsCurrentGeneration(int generation) const noexcept { return generation == m_generation; }

void NntpDispatcher::DialStarted(int serverId, int64_t now) { m_gate.DialStarted(serverId, now); }

void NntpDispatcher::DialSucceeded(int serverId, int64_t now) { m_gate.DialSucceeded(serverId, now); }

void NntpDispatcher::DialFailed(int serverId, int64_t now) { m_gate.DialFailed(serverId, now); }

void NntpDispatcher::DialAbandoned(int serverId) { m_gate.DialAbandoned(serverId); }

Step NntpDispatcher::Settle(ArticleTask& task, int serverId, Outcome outcome, int64_t now)
{
	ServerView* server = Find(serverId);
	if (task.generation != m_generation || !server)
	{
		return Step::Retry;
	}

	// These outcomes need an answer of the server for the article, so the server works.
	if (outcome == Outcome::Finished || outcome == Outcome::NotFound || outcome == Outcome::Rejected ||
		outcome == Outcome::Failed)
	{
		m_lastAnswer[serverId] = ++m_answerCount;
	}

	if (outcome == Outcome::Finished)
	{
		return Step::Finished;
	}
	if (!Admitted(task))
	{
		return Step::Retry;
	}

	// Not sent is not a failure: the article keeps its retries, its server and its place in the queue.
	if (outcome == Outcome::NotAttempted)
	{
		return Step::Continue;
	}
	if (outcome == Outcome::ServerFault)
	{
		if (task.desiredServerId)
		{
			return Step::Failed;
		}
		if (!TooManyFaults(task, serverId, now))
		{
			return Step::Continue;
		}
		task.wantServerId = 0;
		return FailServer(task, serverId, now) ? Step::Continue : Step::Failed;
	}
	// A limit answer is not charged up to MAX_LIMIT_REFUSALS in a row; past that it is an ordinary failure.
	if (outcome == Outcome::ConnectionLimited)
	{
		if (++task.limitRefusals <= MAX_LIMIT_REFUSALS)
		{
			return Step::Continue;
		}
		outcome = Outcome::Failed;
	}
	else
	{
		task.limitRefusals = 0;
	}

	// Article-level failures are retried on the same server while retries remain.
	const bool articleFailed = outcome == Outcome::Failed || outcome == Outcome::Disconnected;
	if (articleFailed)
	{
		task.remainedRetries--;
	}
	task.wantServerId = articleFailed && task.remainedRetries > 0 ? serverId : 0;

	if (!task.wantServerId && task.desiredServerId)
	{
		return Step::Failed;
	}
	if (!task.wantServerId)
	{
		return FailServer(task, serverId, now) ? Step::Continue : Step::Failed;
	}
	return Step::Continue;
}

bool NntpDispatcher::Admitted(const ArticleTask& task) const
{
	return task.generation == m_generation && Admits(task);
}

bool NntpDispatcher::Admits(const ArticleTask& task) const
{
	if (!task.directRenameProbe && std::ranges::binary_search(m_admission.heldFiles, task.fileId))
	{
		return false;
	}
	return !(m_admission.paused && !task.force) && !(m_admission.tempPaused && !task.extraPriority);
}

bool NntpDispatcher::TooManyFaults(ArticleTask& task, int serverId, int64_t now)
{
	const auto answered = m_lastAnswer.find(serverId);
	const bool works = answered != m_lastAnswer.end() && answered->second > task.answersAtLastFault;
	task.answersAtLastFault = m_answerCount;
	if (task.serverFaults == 0)
	{
		task.firstFaultAt = now;
	}
	task.serverFaults++;
	task.faultsOfWorkingServer += works ? 1 : 0;

	if (task.serverFaults < MAX_SERVER_FAULTS)
	{
		return false;
	}
	return task.faultsOfWorkingServer >= MAX_SERVER_FAULTS || HasOtherServer(task, serverId, now) ||
		now - task.firstFaultAt >= m_outagePatience;
}

bool NntpDispatcher::HasOtherServer(const ArticleTask& task, int serverId, int64_t now) const
{
	std::vector<int> failedServers = task.failedServers;
	failedServers.push_back(serverId);
	RouteQuery query;
	query.now = now;
	query.fileTime = task.fileTime;
	query.failedServerIds = failedServers;
	return DecideRoute(m_servers, m_gate, query).outcome != RouteOutcome::Exhausted;
}

bool NntpDispatcher::FailServer(ArticleTask& task, int serverId, int64_t now)
{
	task.failedServers.push_back(serverId);
	// The next server starts with a clean count.
	task.serverFaults = 0;
	task.faultsOfWorkingServer = 0;
	RouteQuery query;
	query.now = now;
	query.fileTime = task.fileTime;
	query.failedServerIds = task.failedServers;
	if (DecideRoute(m_servers, m_gate, query).outcome == RouteOutcome::Exhausted)
	{
		return false;
	}
	task.remainedRetries = m_articleRetries;
	return true;
}

int NntpDispatcher::InUse(int serverId) const
{
	const auto leased = m_busy.find(serverId);
	return leased == m_busy.end() ? 0 : leased->second;
}

bool NntpDispatcher::HasFreeConnection() const noexcept
{
	return std::ranges::any_of(m_servers, [](const ServerView& server)
		{ return server.active && server.freeConnections > 0; });
}

bool NntpDispatcher::HasUsableServer() const noexcept
{
	return std::ranges::any_of(m_servers, [](const ServerView& server) { return server.active; });
}

void NntpDispatcher::ReleaseIdleSession(int serverId)
{
	ServerView* server = Find(serverId);
	if (server && server->freeConnected > 0)
	{
		server->freeConnected--;
	}
}

ServerView* NntpDispatcher::Find(int serverId) { return FindServer(std::span(m_servers), serverId); }

const ServerView* NntpDispatcher::EffectiveWant(const ArticleTask& task) const
{
	const ServerView* want = FindServer(std::span<const ServerView>(m_servers), task.wantServerId);
	if (want && !want->active && !want->quotaBlocked)
	{
		return nullptr;
	}
	return want;
}

} // namespace network::nntp
