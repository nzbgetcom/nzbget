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

#ifndef NETWORK_NNTP_NNTP_DISPATCHER_H
#define NETWORK_NNTP_NNTP_DISPATCHER_H

#include <cstdint>
#include <functional>
#include <map>
#include <random>
#include <vector>
#include "Network.h"

#include "NntpTypes.h"
#include "ServerGate.h"
#include "ServerSelect.h"

namespace network::nntp
{

/// Result of one connection attempt for an article, reported by the slot.
enum class Outcome
{
	Finished,
	NotFound,	  // 430 / 423, article or group missing on this server
	Rejected,	  // content refused (CRC or NZB mismatch); session kept, the server is not asked again for it
	Failed,		  // article incomplete or other article-level error; session kept
	Disconnected, // session broke or could not be established; a failed dial is reported through DialFailed
	NotAttempted, // not executed by the server (not sent, or refused as a pipelined command); no attempt is counted;
				  // only for Settle()
	ServerFault,	  // the session failed before the article started: not charged, a desired-server article fails;
					  // only for Settle()
	SessionDropped,	  // the server was logged in, but dropped the connection or did not answer when it was asked for
					  // this article: not charged up to MAX_SESSION_DROPS, then the server is given up for the
					  // article; a desired-server article fails; only for Settle()
	ConnectionLimited, // the server refused the session at the account's connection limit: not charged, up to
					   // MAX_LIMIT_REFUSALS in a row per article; only for Settle()
};

// Connection-limit answers an article may get in a row before one counts as a failure: the limit is retried, but a
// server that always answers it must not requeue the article forever.
inline constexpr int MAX_LIMIT_REFUSALS = 3;

// Dropped sessions an article may cause before the server is not asked again for it. Some articles always make a server
// drop the connection or never answer: without a limit such an article is requested forever, its download never ends,
// and no other server is asked for it. A server that cannot be reached or refuses the login is not counted, so an outage
// does not fail any article.
inline constexpr int MAX_SESSION_DROPS = 3;

/// Next action for an article. Continue after Release means: acquire again.
enum class Step
{
	Leased,
	Wait,  // no usable connection now; retry later
	Retry, // paused, temp-paused or config generation changed; back to the queue
	Continue,
	Finished,
	Failed,
};

/// The Acquire state a lease releases its connection with. It belongs to the connection, not to an article, so it
/// is a plain value a lease can copy without allocating.
struct Reservation
{
	int generation{0};
	int desiredServerId{0}; // the desired server of the article that opened the connection
	// The lease opens a new session first (a dial): it holds the server's probe until its outcome or its end.
	bool probing{false};
};

struct Acquired
{
	Step step{Step::Wait};
	int serverId{0};
	Reservation reservation{}; // set for Leased only
};

/// Retry state of one article. Begin() creates it; the dispatcher updates it under the component's mutex.
struct ArticleTask
{
	int64_t fileTime{0};	// NZB file time on the clock of "now", the retention reference
	int64_t fileId{0}; // the file the article belongs to; a held file's articles are not admitted
	std::vector<int> failedServers;
	int desiredServerId{0}; // 0 = none
	int generation{0};
	int wantServerId{0}; // 0 = any server of the level
	int remainedRetries{0};
	int limitRefusals{0}; // consecutive ConnectionLimited answers for this article; any other outcome resets it
	int sessionDrops{0}; // SessionDropped outcomes since the last server was given up; see MAX_SESSION_DROPS
	bool force{false};
	bool extraPriority{false};
	// Kept when Acquire restarts the task on a new server list, as fileId is.
	bool directRenameProbe{false};
};

/// Chooses servers for article downloads: level order, group and ignore rules, and temporary blocks.
/// Owns the server snapshot and the block state; performs no I/O and no waiting.
class NntpDispatcher
{
public:
	NntpDispatcher(int64_t retryInterval, int articleRetries);

	/// Replaces the snapshot and starts a new config generation; tasks of older generations get Step::Retry.
	void SetServers(std::vector<ServerView> servers);
	/// pause or quota stops articles that are not forced; tempPause stops articles without extra priority; the
	/// articles of a held file wait even when forced.
	void SetAdmission(Admission admission);
	/// Sets only the global and temporary pauses; the held files stay as they were.
	void SetPauseFlags(bool paused, bool tempPaused);
	/// Takes the server out of selection until Activate or SetServers brings it back. Its idle sessions are never used;
	/// they close at the idle sweep.
	void Deactivate(int serverId);
	/// Puts a deactivated server back into selection, unless it has no connections or is quota-blocked.
	void Activate(int serverId);

	ArticleTask Begin(int64_t fileTime, int desiredServerId, bool force, bool extraPriority) const;
	/// mayOpen(serverId) false: a server with no idle session is not chosen to open a new one (empty: always allowed).
	Acquired Acquire(ArticleTask& task, int64_t now, const std::function<bool(int)>& mayOpen = {});
	/// Earliest moment a server with a free connection, which only the pacing holds back, may be dialed; empty if none.
	/// Invariant: a Wait with no dial time must be woken by an event (Complete, Submit, SetAdmission, SetServers,
	/// DialSucceeded).
	std::optional<int64_t> NextDialAt(int64_t now) const;
	/// False while a held file holds the task (its direct-rename probe excepted) or a pause holds an unforced or
	/// non-extra task.
	bool Admits(const ArticleTask& task) const;
	/// Admits a task to a connection that is already leased for serverId, without taking a count. The lease holds
	/// the connection and its server was selected by Acquire, so the block state and the selection are not checked
	/// again (DecideRoute also clears the gate). False leaves the task queued.
	bool Join(ArticleTask& task, int serverId, int64_t now);
	/// Whether Join would accept the task on serverId, without changing the task.
	bool CanJoin(const ArticleTask& task, int serverId, int64_t now) const;
	/// The retry state of one article after its attempt. It does not return the connection; see ReleaseConnection().
	Step Settle(ArticleTask& task, int serverId, Outcome outcome, int64_t now);
	/// Returns one leased connection. sessionLive: the session can still serve the next article of the lease.
	void ReleaseConnection(const Reservation& reservation, int serverId, bool sessionLive);
	/// A dial to the server opened a session; the gate gives back one step of its pacing.
	/// A session is dialed outside Acquire, after a failed liveness probe: the gate paces it as a dial it started.
	void DialStarted(int serverId, int64_t now);
	void DialSucceeded(int serverId, int64_t now);
	/// A dial to the server was refused or timed out; the gate paces the next one.
	void DialFailed(int serverId, int64_t now);
	/// The lease that held the server's probe ended without a dial outcome.
	void DialAbandoned(int serverId);
	/// An idle connection with a live session is closed: it no longer counts as freeConnected.
	/// Approximate: Acquire does not know which slot it takes, so freeConnected may undercount.
	void ReleaseIdleSession(int serverId);
	/// Connections of the server that leases hold now. Idle connections are not counted: they give their reservation back.
	int InUse(int serverId) const;
	/// True when an active server has a connection slot left for another lease.
	bool HasFreeConnection() const noexcept;
	/// True when any server is active (configured with connections and not quota-blocked).
	bool HasUsableServer() const noexcept;
	/// False while the gate paces dials to the server after refusals.
	bool MayDial(int serverId) const;
	/// True when @p generation is the current server snapshot generation.
	bool IsCurrentGeneration(int generation) const noexcept;

private:
	bool Admitted(const ArticleTask& task) const;
	// Adds the server to the article's failed list and returns false when no route remains.
	bool FailServer(ArticleTask& task, int serverId, int64_t now);
	ServerView* Find(int serverId);
	// The requested server while it is still active or quota-blocked; null when it no longer constrains the task.
	const ServerView* EffectiveWant(const ArticleTask& task) const;

	std::vector<ServerView> m_servers;
	/// Leases in flight per server id. Kept apart from the snapshot: a snapshot that sets connections to 0 (quota) must not lose them.
	std::map<int, int> m_busy;
	std::vector<size_t> m_candidates;
	ServerGate m_gate;
	int m_articleRetries;
	int m_generation{0};
	Admission m_admission;
	std::mt19937 m_random{std::random_device{}()};
};

} // namespace network::nntp

#endif
