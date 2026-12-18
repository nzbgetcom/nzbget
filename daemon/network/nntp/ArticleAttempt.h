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

#ifndef NETWORK_NNTP_ARTICLE_ATTEMPT_H
#define NETWORK_NNTP_ARTICLE_ATTEMPT_H

#include <chrono>
#include <functional>
#include <memory>
#include <optional>

#include "Async.h"
#include "ArticleFetcher.h"
#include "ArticleSink.h"
#include "LeaseState.h"
#include "RateLimiter.h"
#include "ServerOutageLog.h"
#include "ServerStatusLatency.h"
#include "SessionOpener.h"

namespace network::nntp
{

/// Creates the sink that receives the decoded bytes of one article. Called on the slot executor.
using SinkFactory = std::function<std::unique_ptr<ArticleSink>(const ArticleJob&)>;

/// What an attempt needs from its owner. Each hook takes the lock it needs itself; Run holds none. Called on the lease coroutine.
struct AttemptHooks
{
	// Takes the next queued article this lease may serve and appends it to lease.members. False when none fits.
	std::function<bool(LeaseState&)> claim;
	// Settles the lease's oldest article: publishes it or requeues it. Called once its sink is closed.
	std::function<void(LeaseState&)> finish;
	std::function<void(LeaseState&, const SessionOutcome&)> dialRefused;
	std::function<void(LeaseState&)> redialStarted; // an open session was lost: the re-dial counts as a dial start
	std::function<void(LeaseState&, bool dialed)> probeEnded; // the probe of a dial or of a reused session ends
	std::function<std::optional<PipelineMode>(int)> pipeliningRefused;
	std::function<void(int)> pipeliningAccepted; // a fetch of the server got a pipelined article and no refusal
	std::function<void()> postPump;
	// Decides the undecided articles after a cancel: the articles of cancelled files (and all on Stop) are reported
	// Canceled; the rest were not attempted and are requeued without charge.
	std::function<void(LeaseState&, const ArticleReport&)> canceled;
};

/// The owner's thread-safe parts and options, by reference. They must outlive the attempt.
struct AttemptDeps
{
	std::chrono::seconds idleProbeAfter;
	bool crcCheck;
	bool rawArticle;
	std::chrono::milliseconds articleTimeout;
	const std::unique_ptr<ConnectorFactory>& connectors;
	const SinkFactory& sinkFactory;
	ServerOutageLog& outages;
	ServerStatusLatency& statusLatency;
	RateLimiter& rateLimiter;
	const std::function<void(size_t)>& onBodyBytes;
	AttemptHooks hooks;
};

/// Runs the articles of one lease on its connection: probes or dials it, then pulls articles into one session and
/// settles each one as the server decides it.
class ArticleAttempt
{
public:
	explicit ArticleAttempt(AttemptDeps deps);

	/// Awaited by the lease's coroutine. Articles still undecided when it returns are decided by the session's error.
	Awaitable<void> Run(LeaseState& lease);

private:
	std::optional<NextArticle> PullArticle(LeaseState& lease);
	Awaitable<void> SettleFront(LeaseState& lease, ArticleReport report);

	AttemptDeps m_deps;
};

} // namespace network::nntp

#endif // NETWORK_NNTP_ARTICLE_ATTEMPT_H
