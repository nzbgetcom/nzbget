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

#include "ArticleFetcher.h"
#include "Log.h"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <deque>
#include <memory>
#include <new>
#include <vector>

#include "ArticleDecoder.h"
#include "ArticleSink.h"
#include "NntpClient.h"
#include "Reply.h"

namespace network::nntp
{

namespace
{

bool IsArticleMissing(Error error) noexcept { return error == Error::NntpArticleNotFound; }

// 500 says the server does not know the command. 501 is about one article's request, for example a
// malformed message-id, so it fails that article and says nothing about the command itself.
bool IsCommandRejected(Error error) noexcept { return error == Error::NntpUnknownCommand; }

// Indexed by DecodeStatus. A status without a cause of its own reports the generic text.
constexpr std::array<const char*, 7> DECODE_FAILURE_REASONS = {
	"Decoding failed",						   // UnknownError
	"Decoding failed",						   // Finished: never reported as a failure
	"Decoding failed: article incomplete",	   // ArticleIncomplete
	"Decoding failed: CRC-Error",			   // CrcError
	"Decoding failed: size mismatch",		   // InvalidSize
	"Decoding failed: no binary data found",   // NoBinaryData
	"Decoding failed",						   // InvalidHeader
};
static_assert(DECODE_FAILURE_REASONS.size() == static_cast<size_t>(DecodeStatus::InvalidHeader) + 1);

struct InFlight
{
	NextArticle article;
	// When the request was written: its rtt runs from here to the end of its body.
	std::chrono::steady_clock::time_point sentAt;
	// Sent while another request was unanswered: a rejection of it shows the server does not pipeline.
	bool pipelined{false};
	// Measured body-busy time of requests ahead of it that have completed: it is queued in its round trip.
	std::chrono::milliseconds ahead{0};
};

// Pulls articles until the window is full or the source has none now, then sends them in one write. The pulled
// articles stay in flight even when the write fails: the session error decides them.
Awaitable<Result<void>> SendTopUp(NntpClient& client, PipelineWindow& pipeline,
								  const std::function<std::optional<NextArticle>()>& next,
								  std::deque<InFlight>& inFlight, std::vector<std::string_view>& outbound,
								  BodyCommand command)
{
	const size_t first = inFlight.size();
	while (inFlight.size() < pipeline.Window())
	{
		std::optional<NextArticle> article = next();
		if (!article)
		{
			break;
		}
		inFlight.push_back(InFlight{*article});
	}
	if (inFlight.size() == first)
	{
		co_return Result<void>{};
	}

	outbound.clear();
	for (size_t index = first; index < inFlight.size(); ++index)
	{
		outbound.push_back(inFlight[index].article.request.messageId);
	}
	const auto sentAt = std::chrono::steady_clock::now();
	if (auto sent = co_await client.SendBodyBatch(outbound, command); sent.has_error())
	{
		co_return sent.error();
	}
	const bool behindUnanswered = first > 0;
	const bool batched = inFlight.size() - first > 1;
	for (size_t index = first; index < inFlight.size(); ++index)
	{
		inFlight[index].pipelined = behindUnanswered || batched;
		inFlight[index].sentAt = sentAt;
	}
	co_return Result<void>{};
}

struct FormatDecision
{
	ArticleFormat format{ArticleFormat::Unknown};
	Error error{Error::None};
	bool emptyBody{false};
};

/// Books bytes the decoder consumed against the rate limit and waits for their slot. Counting at
/// consumption, not at socket reads, covers every byte: ReadBodyStatus and format detection may
/// already have buffered the start of the body. A cancel ends the wait with operation_aborted.
Awaitable<void> Pace(RateLimiter* limiter, size_t bytes)
{
	if (limiter == nullptr || bytes == 0)
	{
		co_return;
	}
	const auto delay = limiter->AcquireDelay(bytes, RateLimiter::NowNs());
	if (delay > std::chrono::microseconds{0})
	{
		asio::steady_timer timer(co_await asio::this_coro::executor);
		timer.expires_after(delay);
		co_await timer.async_wait(asio::use_awaitable);
	}

	co_return;
}

/// Peeks at the first body line to pick the decoder format. Preamble lines are dropped;
/// the format line itself stays in the buffer for the decoder. An ARTICLE reply starts with
/// the article headers, which are skipped through their blank separator line first.
Awaitable<FormatDecision> DetectBodyFormat(NntpClient& client, bool rawMode, bool skipHeaders)
{
	if (rawMode)
	{
		co_return FormatDecision{ArticleFormat::Raw};
	}

	for (;;)
	{
		const std::span<char> pending = client.Buffer().Pending();
		const auto newline = std::find(pending.begin(), pending.end(), '\n');
		if (newline == pending.end())
		{
			if (auto filled = co_await client.Fill(); filled.has_error())
			{
				co_return FormatDecision{{}, filled.error(), false};
			}
			continue;
		}

		const size_t lineSize = static_cast<size_t>(newline - pending.begin()) + 1;
		const std::string_view line(pending.data(), lineSize);
		if (line == ".\r\n" || line == ".\n")
		{
			client.Buffer().Consume(lineSize);
			co_return FormatDecision{ArticleFormat::Unknown, Error::None, true};
		}

		if (skipHeaders)
		{
			skipHeaders = line != "\r\n" && line != "\n";
			client.Buffer().Consume(lineSize);
			continue;
		}

		const ArticleFormat format = ArticleDecoder::DetectFormat(line, false);
		if (format != ArticleFormat::Unknown)
		{
			co_return FormatDecision{format};
		}
		client.Buffer().Consume(lineSize);
	}
}

/// Largest decoded size of a non-raw article: yEnc declares it, UU is bounded by the NZB bytes
/// (uuencoded text is longer than the data it carries). An unknown NZB size leaves the hard cap.
int64_t DecodedBound(const ArticleMeta& meta, const ArticleExpectation& expect) noexcept
{
	if (meta.format == ArticleFormat::Yenc)
	{
		return meta.size;
	}
	return expect.encodedBytes > 0 ? expect.encodedBytes : MAX_ARTICLE_BYTES;
}

void LogExpectationMismatch(const char* where, const ArticleMeta& meta, const ArticleExpectation& expect,
							std::string_view messageId)
{
	detail("Article %.*s failed, %s: header does not match the NZB (meta size=%lld fileSize=%lld offset=%lld "
		   "multipart=%d name=[%.80s]; expect bytes=%lld maxFileSize=%lld)",
		   (int)messageId.size(), messageId.data(), where, (long long)meta.size, (long long)meta.fileSize,
		   (long long)meta.offset, (int)meta.multipart, meta.name.c_str(), (long long)expect.encodedBytes,
		   (long long)expect.maxFileSize);
}

struct BodyResult
{
	int64_t bytes{0};
	bool failed{false};
	Error error{Error::None}; // article-level reason when failed
	Error sessionError{Error::None};
};

// Staged bytes are written in one call once free tail drops below one TLS record: smaller writes cost a sink call each.
constexpr size_t FLUSH_TAIL = size_t{16} * 1024;

// Writes all staged decoded bytes in one call and frees them; the span is valid only during the call.
Awaitable<Error> FlushStaged(NntpClient& client, ArticleSink& sink)
{
	const std::span<char> staged = client.Buffer().Staged();
	if (staged.empty())
	{
		co_return Error::None;
	}
	auto written = co_await sink.Write(staged);
	client.Buffer().ReleaseStaged();
	co_return written.has_error() ? written.error() : Error::None;
}

// Fill() reads into the free tail, and staged bytes keep their space: write them out first when the tail runs low.
Awaitable<Error> ReserveReadRoom(NntpClient& client, ArticleSink& sink)
{
	if (client.Buffer().FreeTail() >= FLUSH_TAIL)
	{
		co_return Error::None;
	}
	co_return co_await FlushStaged(client, sink);
}

// Opens the sink once the decoded article matches the NZB.
Awaitable<Error> BeginSink(ArticleSink& sink, const ArticleDecoder& decoder, const ArticleRequest& request,
						   const char* where)
{
	if (!MatchesExpectation(decoder.Meta(), request.expect))
	{
		LogExpectationMismatch(where, decoder.Meta(), request.expect, request.messageId);
		co_return Error::ArticleMismatch;
	}
	auto begun = co_await sink.Begin(decoder.Meta(), request.expectedOffset);
	co_return begun.has_error() ? begun.error() : Error::None;
}

Awaitable<BodyResult> ReadArticleBody(NntpClient& client, ArticleDecoder& decoder, ArticleSink& sink,
									  const ArticleRequest& request, const FetchOptions& options)
{
	BodyResult body;
	bool started = false;
	bool sinkFailed = false;

	for (;;)
	{
		const std::span<char> pending = client.Buffer().Pending();
		if (pending.empty())
		{
			if (const Error error = co_await ReserveReadRoom(client, sink); error != Error::None)
			{
				sinkFailed = true;
				body.error = error;
			}
			if (auto filled = co_await client.Fill(); filled.has_error())
			{
				body.sessionError = filled.error();
				co_return body;
			}
			continue;
		}

		const DecodeStep step = decoder.Decode(pending, client.Buffer().DecodeDest());
		body.bytes += step.produced;
		client.Buffer().Consume(step.consumed);
		client.Buffer().Stage(step.produced);
		const bool bounded = decoder.Meta().format != ArticleFormat::Raw;
		if (step.produced > 0 && !sinkFailed && bounded && body.bytes > DecodedBound(decoder.Meta(), request.expect))
		{
			sinkFailed = true;
			// UU is bounded by the NZB, so an overflow means the article is not the NZB's; yEnc is bounded by its own
			// header.
			body.error = decoder.Meta().format == ArticleFormat::Ux ? Error::ArticleMismatch : Error::ProtocolViolation;
		}
		if (step.produced > 0 && !sinkFailed)
		{
			if (!started)
			{
				started = true;
				if (const Error error = co_await BeginSink(sink, decoder, request, "start of body");
					error != Error::None)
				{
					sinkFailed = true;
					body.error = error;
				}
			}
		}
		if (sinkFailed)
		{
			client.Buffer().ReleaseStaged();
		}
		if (options.rateLimiter)
		{
			co_await Pace(options.rateLimiter, step.consumed);
		}

		if (step.complete)
		{
			if (!sinkFailed)
			{
				if (const Error error = co_await FlushStaged(client, sink); error != Error::None)
				{
					sinkFailed = true;
					body.error = error;
				}
			}
			client.FinishBody();
			if (sinkFailed)
			{
				body.failed = true;
				co_return body;
			}
			if (!started)
			{
				started = true;
				if (const Error error = co_await BeginSink(sink, decoder, request, "end of body");
					error != Error::None)
				{
					body.failed = true;
					body.error = error;
					co_return body;
				}
			}
			if (const DecodeStatus status = decoder.Finish(); status != DecodeStatus::Finished)
			{
				const char* reason = DECODE_FAILURE_REASONS[static_cast<size_t>(status)];
				detail("%s (article %.*s, %lld bytes decoded)", reason, (int)request.messageId.size(),
					   request.messageId.data(), (long long)body.bytes);
				body.failed = true;
				body.error = status == DecodeStatus::CrcError ? Error::CrcMismatch : Error::ProtocolViolation;
				co_return body;
			}
			auto ended = co_await sink.End(decoder.Meta());
			if (ended.has_error())
			{
				body.failed = true;
				body.error = ended.error();
			}
			co_return body;
		}

		if (step.consumed == 0 && step.produced == 0)
		{
			if (const Error error = co_await ReserveReadRoom(client, sink); error != Error::None)
			{
				sinkFailed = true;
				body.error = error;
			}
			if (auto filled = co_await client.Fill(); filled.has_error())
			{
				body.sessionError = filled.error();
				co_return body;
			}
		}
	}
}

// Hands one decided article to its owner, which closes the sink before the session goes on.
Awaitable<void> Settle(const FetchOptions& options, ArticleOutcome outcome, Error error, int64_t bytes,
					   std::chrono::milliseconds rtt, ServerReply reply = {})
{
	co_await options.settled(ArticleReport{outcome, error, bytes, rtt, std::move(reply)});
}

Awaitable<FetchResult> FetchArticlesImpl(NntpClient& client, ArticleDecoder& decoder, PipelineWindow& pipeline,
										 FetchOptions options)
{
	FetchResult result;
	std::deque<InFlight> inFlight;
	std::vector<std::string_view> outbound;
	const BodyCommand command = (options.rawMode || options.useArticle) ? BodyCommand::Article : BodyCommand::Body;
	const bool skipHeaders = options.useArticle && !options.rawMode;

	// A session error ends the session. The articles in flight are not settled here: the owner decides them from the
	// error, and a cancel is decided the same way.
	const auto failSession = [&](Error error, const ServerReply& reply = {})
	{
		result.error = error;
		result.reply = reply;
	};

	bool awaitingFirstStatus = true;
	for (;;)
	{
		if (auto sent = co_await SendTopUp(client, pipeline, options.next, inFlight, outbound, command);
			sent.has_error())
		{
			// A write to a session the server dropped fails before any reply byte: the same loss as a read.
			if (awaitingFirstStatus && options.reusedSession && client.LostBeforeReply(sent.error()))
			{
				result.idleLost = true;
				result.error = sent.error();
				co_return result;
			}
			failSession(sent.error());
			result.serverFault = IsServerFault(sent.error());
			co_return result;
		}
		if (inFlight.empty())
		{
			break;
		}

		const InFlight sent = inFlight.front();
		const ArticleRequest request = sent.article.request;
		const auto elapsedSinceSent = [&sent](std::chrono::steady_clock::time_point at)
		{
			return std::chrono::duration_cast<std::chrono::milliseconds>(at - sent.sentAt);
		};
		const auto status = co_await client.ReadBodyStatus(request.messageId, command);
		const auto statusDone = std::chrono::steady_clock::now();
		const bool firstCommand = awaitingFirstStatus;
		awaitingFirstStatus = false;
		inFlight.pop_front();
		if (status.has_error())
		{
			const Error error = status.error();
			if (firstCommand && options.reusedSession && client.LostBeforeReply(error))
			{
				result.idleLost = true;
				result.error = error;
				co_return result;
			}
			if (IsArticleMissing(error))
			{
				++result.notFound;
				co_await Settle(options, ArticleOutcome::NotFound, error, 0,
								elapsedSinceSent(std::chrono::steady_clock::now()), client.LastReply());
				continue;
			}
			if (error == Error::NntpSyntaxError)
			{
				// The connection keeps its window: the next request on it is still pipelined.
				++result.failed;
				co_await Settle(options, ArticleOutcome::Failed, error, 0,
								elapsedSinceSent(std::chrono::steady_clock::now()), client.LastReply());
				continue;
			}
			if (IsCommandRejected(error))
			{
				++result.failed;
				// A pipelined 500 blames the pipeline, so its article is refused (not charged) and the server decides
				// whether to stop pipelining. A lone 500 on BODY is refused too, and the owner counts it toward the BODY
				// pin. Neither costs the article anything, and neither changes this connection's window.
				result.pipeliningRejected = result.pipeliningRejected || sent.pipelined;
				if (sent.pipelined)
				{
					co_await Settle(options, ArticleOutcome::Refused, error, 0, {});
				}
				else if (command == BodyCommand::Body)
				{
					result.bodyRejected = true;
					co_await Settle(options, ArticleOutcome::Refused, error, 0,
									elapsedSinceSent(std::chrono::steady_clock::now()), client.LastReply());
				}
				else
				{
					co_await Settle(options, ArticleOutcome::Pending, error, 0, {}, client.LastReply());
				}
				continue;
			}
			failSession(error, client.LastReply());
			// 503 refuses a feature, which one article's request can ask for: it stays the article's failure.
			result.serverFault = IsServerFault(error) && client.LastReply().code != 503;
			co_return result;
		}

		const FormatDecision format = co_await DetectBodyFormat(client, options.rawMode, skipHeaders);
		if (format.error != Error::None)
		{
			failSession(format.error);
			co_return result;
		}
		const auto bodyTimeAhead = [&inFlight, statusDone](std::chrono::steady_clock::time_point done)
		{
			const auto bodyMs = std::chrono::duration_cast<std::chrono::milliseconds>(done - statusDone);
			for (InFlight& queued : inFlight)
			{
				queued.ahead += bodyMs;
			}
			return bodyMs;
		};
		if (format.emptyBody)
		{
			detail("Article %.*s failed, no binary data found: server returned an empty body",
				   (int)request.messageId.size(), request.messageId.data());
			client.FinishBody();
			const auto bodyDone = std::chrono::steady_clock::now();
			bodyTimeAhead(bodyDone);
			++result.failed;
			co_await Settle(options, ArticleOutcome::Failed, Error::ProtocolViolation, 0,
							elapsedSinceSent(bodyDone));
			continue;
		}

		decoder.Create(format.format, options.crcCheck);
		const BodyResult body = co_await ReadArticleBody(client, decoder, *sent.article.sink, request, options);
		if (body.sessionError != Error::None)
		{
			failSession(body.sessionError);
			co_return result;
		}
		const auto bodyDone = std::chrono::steady_clock::now();
		const auto bodyMs = bodyTimeAhead(bodyDone);
		const auto roundMs = elapsedSinceSent(bodyDone);
		if (body.failed)
		{
			++result.failed;
			co_await Settle(options, ArticleOutcome::Failed, body.error, body.bytes, roundMs);
			continue;
		}
		++result.completed;
		result.pipelinedCompleted += sent.pipelined ? 1 : 0;
		// Only completed bodies measure the connection; a failed or canceled request says nothing about its load.
		pipeline.RecordBody(roundMs, bodyMs, sent.ahead);
		ArticleReport report{ArticleOutcome::Ok, Error::None, body.bytes, roundMs};
		report.meta = decoder.Meta();
		co_await options.settled(std::move(report));
	}

	co_return result;
}

} // namespace

Awaitable<FetchResult> FetchArticles(NntpClient& client, ArticleDecoder& decoder, PipelineWindow& pipeline,
									 FetchOptions options)
{
	if (!options.next || !options.settled)
	{
		FetchResult result;
		result.error = Error::InvalidState;
		co_return result;
	}
	try
	{
		co_return co_await FetchArticlesImpl(client, decoder, pipeline, std::move(options));
	}
	catch (const std::bad_alloc&)
	{
		// The session cannot continue: the owner decides its articles from the error, as for any session error.
		FetchResult result;
		result.error = Error::ResourceExhausted;
		co_return result;
	}
}

} // namespace network::nntp
