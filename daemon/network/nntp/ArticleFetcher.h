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

#ifndef NETWORK_NNTP_ARTICLE_FETCHER_H
#define NETWORK_NNTP_ARTICLE_FETCHER_H

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string_view>

#include "Network.h"
#include "ArticleExpectation.h"
#include "DecodeTypes.h"
#include "PipelineWindow.h"
#include "RateLimiter.h"
#include "Reply.h"
#include "WrittenRanges.h"

namespace network::nntp
{

class ArticleDecoder;
class ArticleSink;
class NntpClient;

/// One article to fetch. messageId includes the angle brackets, as NntpClient expects.
struct ArticleRequest
{
	std::string_view messageId;
	int64_t expectedOffset{0};
	ArticleExpectation expect;
};

/// The next article a session sends: its request and the sink that receives its bytes.
struct NextArticle
{
	ArticleRequest request;
	ArticleSink* sink{nullptr};
};

/// Final state of one article. Pending means the server did not decide it: the session failed while it was in flight,
/// or a lone 500 rejected an ARTICLE. The owner requeues it. Canceled means the owner canceled it, so it is never
/// requeued.
enum class ArticleOutcome : uint8_t
{
	Pending,
	Ok,
	NotFound,
	Failed,
	Canceled,
	// The server refused the command (a pipelined request, or a lone BODY it may not support), so the article was not
	// executed; its retries are kept.
	Refused,
};

inline constexpr std::string_view ToString(ArticleOutcome outcome) noexcept
{
	switch (outcome)
	{
		case ArticleOutcome::Pending: return "pending";
		case ArticleOutcome::Ok: return "ok";
		case ArticleOutcome::NotFound: return "not found";
		case ArticleOutcome::Failed: return "failed";
		case ArticleOutcome::Canceled: return "canceled";
		case ArticleOutcome::Refused: return "refused";
	}
	return "unknown";
}

/// Per-request result. error is set for Failed, Canceled and Refused. bytes counts decoded payload
/// bytes; rtt runs from writing the request to the end of its body, so queueing behind earlier articles is included.
struct ArticleReport
{
	ArticleOutcome outcome{ArticleOutcome::Pending};
	Error error{Error::None};
	int64_t bytes{0};
	std::chrono::milliseconds rtt{0};
	ServerReply reply; // the server's answer behind the error, when it sent one
	ArticleMeta meta; // set on Ok: where the article belongs and its name

	/// A cancel reaches the queue as an outcome or as an error; either one means the article is never requeued.
	bool IsCanceled() const noexcept { return outcome == ArticleOutcome::Canceled || error == Error::Canceled; }
};

struct FetchOptions
{
	/// Shared byte-rate limit for article bodies; nullptr means unlimited. Owned by the caller.
	RateLimiter* rateLimiter{nullptr};
	/// Receives the body bytes the decoder consumed. Runs on the network executor and must not block.
	std::function<void(size_t)> onBodyBytes;
	/// Supplies the next article to send, or nothing when there is none to send now. Runs on the network executor
	/// between two sends and must not block. The request's strings must outlive the article's settlement.
	std::function<std::optional<NextArticle>()> next;
	/// Receives the report of each article once the server has decided it, in send order. The owner closes the
	/// article's sink in this call, so the session waits for it. An article still in flight when the session ends is
	/// not reported: FetchResult says why the session ended.
	std::function<Awaitable<void>(ArticleReport&&)> settled;
	bool crcCheck{true};
	bool rawMode{false};
	/// The server does not support BODY: send ARTICLE and skip the article header block before decoding. rawMode
	/// already sends ARTICLE and keeps the headers.
	bool useArticle{false};
	/// The session was open before this fetch. Its first command lost before any reply byte is idle-lost, not a failure.
	bool reusedSession{false};
};

/// Outcome of one session on one connection. A session error stops the session; article
/// errors (430, CRC, sink) are counted and the session stays usable.
struct FetchResult
{
	size_t completed{0};
	// Of the completed, those sent behind another unanswered request: only they show that the server pipelines.
	size_t pipelinedCompleted{0};
	size_t notFound{0};
	size_t failed{0};
	// The server's answer behind the session error, when it sent one.
	ServerReply reply;
	Error error{Error::None};
	// The server rejected a pipelined command, i.e. sent behind another unanswered request.
	bool pipeliningRejected{false};
	// A lone BODY was rejected with 500: the server may lack BODY and the owner can retry it with ARTICLE.
	bool bodyRejected{false};
	// The reused session was lost before its first command was answered: no article was attempted (see
	// FetchOptions::reusedSession).
	bool idleLost{false};
	// The session failed before the server answered for the oldest article: see IsServerFault().
	bool serverFault{false};
};

/// Fetches the articles of one session over one connection with a sliding pipeline window, refilled after every
/// reply. Every sent request gets exactly one status read, in order. Articles come from options.next; the session
/// ends when it has none and nothing is in flight, or on a session error.
Awaitable<FetchResult> FetchArticles(NntpClient& client, ArticleDecoder& decoder, PipelineWindow& pipeline,
									 FetchOptions options);

} // namespace network::nntp

#endif // NETWORK_NNTP_ARTICLE_FETCHER_H
