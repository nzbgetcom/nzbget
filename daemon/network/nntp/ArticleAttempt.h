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
#include "AttemptHost.h"
#include "LeaseState.h"
#include "RateLimiter.h"
#include "ServerOutageLog.h"
#include "SessionOpener.h"

namespace network::nntp
{

/// Creates the sink that receives the decoded bytes of one article. Called on the slot executor.
using SinkFactory = std::function<std::unique_ptr<ArticleSink>(const ArticleJob&)>;

/// The owner's thread-safe parts and options, by reference. They must outlive the attempt.
struct AttemptDeps
{
	std::chrono::seconds idleProbeAfter;
	const std::unique_ptr<ConnectorFactory>& connectors;
	const SinkFactory& sinkFactory;
	ServerOutageLog& outages;
	RateLimiter& rateLimiter;
	const std::function<void(size_t)>& onBodyBytes;
	const std::function<void(int, size_t)>& onServerBytes;
	bool crcCheck;
	bool rawArticle;
};

/// Runs the articles of one lease on its connection: probes or dials it, then pulls articles into one session and
/// settles each one as the server decides it.
class ArticleAttempt
{
public:
	ArticleAttempt(AttemptHost& host, AttemptDeps deps);

	/// Awaited by the lease's coroutine. Articles still undecided when it returns are decided by the session's error.
	Awaitable<void> Run(LeaseState& lease);

private:
	Awaitable<bool> OpenSession(LeaseState& lease, bool& reused);
	Awaitable<bool> JoinGroup(LeaseState& lease, bool reused, bool& groupSent);
	Awaitable<FetchResult> Fetch(LeaseState& lease, bool reusedSession);
	Awaitable<std::exception_ptr> CloseUnsettledSinks(LeaseState& lease);
	void DecideRemaining(LeaseState& lease, const FetchResult& fetched);
	std::optional<NextArticle> PullArticle(LeaseState& lease);
	void CountReceived(LeaseState& lease);
	Awaitable<void> SettleFront(LeaseState& lease, ArticleReport report);

	AttemptHost& m_host;
	AttemptDeps m_deps;
};

} // namespace network::nntp

#endif // NETWORK_NNTP_ARTICLE_ATTEMPT_H
