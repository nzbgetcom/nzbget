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

#include "ArticleDeadline.h"
#include "ArticleDecoder.h"
#include "ArticleSink.h"
#include "NntpClient.h"
#include "Reply.h"

namespace network::nntp
{

namespace
{

bool IsArticleMissing(Error error) noexcept { return error == Error::NntpArticleNotFound; }

// 500 says the server does not know the pipelined command. 501 is about one article's request, for example a
// malformed message-id, so it fails that article and says nothing about pipelining.
bool IsPipeliningRejected(Error error) noexcept { return error == Error::NntpUnknownCommand; }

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
	// Sent while another request was unanswered: a rejection of it shows the server does not pipeline.
	bool pipelined{false};
	// When the request was written: its rtt runs from here to the end of its body.
	std::chrono::steady_clock::time_point sentAt;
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
/// the format line itself stays in the buffer for the decoder.
Awaitable<FormatDecision> DetectBodyFormat(NntpClient& client, bool rawMode)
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

		const ArticleFormat format = ArticleDecoder::DetectFormat(line, false);
		if (format != ArticleFormat::Unknown)
		{
			co_return FormatDecision{format};
		}
		client.Buffer().Consume(lineSize);
	}
}

/// Largest decoded size of a non-raw article: yEnc declares it, UU is bounded by the NZB bytes
/// (uuencoded text is longer than the data it carries).
int64_t DecodedBound(const ArticleMeta& meta, const ArticleExpectation& expect) noexcept
{
	return meta.format == ArticleFormat::Yenc ? meta.size : expect.encodedBytes;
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
	bool failed{false};
	Error error{Error::None}; // article-level reason when failed
	Error sessionError{Error::None};
	int64_t bytes{0};
};

// Staged bytes are written in one call once free tail drops below one TLS record: smaller writes cost a sink call each.
constexpr size_t FLUSH_TAIL = size_t{16} * 1024;

// Writes all staged decoded bytes in one call and frees them; the span is valid only during the call.
Awaitable<Error> FlushStaged(NntpClient& client, ArticleSink& sink, ArticleDeadline& deadline)
{
	const std::span<char> staged = client.Buffer().Staged();
	if (staged.empty())
	{
		co_return Error::None;
	}
	deadline.Pause();
	auto written = co_await sink.Write(staged);
	deadline.Resume();
	client.Buffer().ReleaseStaged();
	co_return written.has_error() ? written.error() : Error::None;
}

// Fill() reads into the free tail, and staged bytes keep their space: write them out first when the tail runs low.
Awaitable<Error> ReserveReadRoom(NntpClient& client, ArticleSink& sink, ArticleDeadline& deadline)
{
	if (client.Buffer().FreeTail() >= FLUSH_TAIL)
	{
		co_return Error::None;
	}
	co_return co_await FlushStaged(client, sink, deadline);
}

// Opens the sink once the decoded article matches the NZB; the call is not part of the article budget.
Awaitable<Error> BeginSink(ArticleSink& sink, ArticleDeadline& deadline, const ArticleDecoder& decoder,
						   const ArticleRequest& request, const char* where)
{
	if (!MatchesExpectation(decoder.Meta(), request.expect))
	{
		LogExpectationMismatch(where, decoder.Meta(), request.expect, request.messageId);
		co_return Error::ArticleMismatch;
	}
	deadline.Pause();
	auto begun = co_await sink.Begin(decoder.Meta(), request.expectedOffset);
	deadline.Resume();
	co_return begun.has_error() ? begun.error() : Error::None;
}

Awaitable<BodyResult> ReadArticleBody(NntpClient& client, ArticleDecoder& decoder, ArticleSink& sink,
									  const ArticleRequest& request, const FetchOptions& options,
									  ArticleDeadline& deadline)
{
	BodyResult body;
	bool started = false;
	bool sinkFailed = false;

	for (;;)
	{
		const std::span<char> pending = client.Buffer().Pending();
		if (pending.empty())
		{
			if (const Error error = co_await ReserveReadRoom(client, sink, deadline); error != Error::None)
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
				if (const Error error = co_await BeginSink(sink, deadline, decoder, request, "start of body");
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
		if (options.onBodyBytes && step.consumed > 0)
		{
			options.onBodyBytes(step.consumed);
		}
		if (options.rateLimiter)
		{
			deadline.Pause();
			co_await Pace(options.rateLimiter, step.consumed);
			deadline.Resume();
		}

		if (step.complete)
		{
			if (!sinkFailed)
			{
				if (const Error error = co_await FlushStaged(client, sink, deadline); error != Error::None)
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
				if (const Error error = co_await BeginSink(sink, deadline, decoder, request, "end of body");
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
			deadline.Pause();
			auto ended = co_await sink.End(decoder.Meta());
			deadline.Resume();
			if (ended.has_error())
			{
				body.failed = true;
				body.error = ended.error();
			}
			co_return body;
		}

		if (step.consumed == 0 && step.produced == 0)
		{
			if (const Error error = co_await ReserveReadRoom(client, sink, deadline); error != Error::None)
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
// The owner's work on a settled article is not network time, so the budget is paused until the next status wait.
Awaitable<void> Settle(const FetchOptions& options, ArticleDeadline& deadline, ArticleOutcome outcome, Error error,
					   int64_t bytes, std::chrono::milliseconds rtt, ServerReply reply = {})
{
	deadline.Pause();
	co_await options.settled(ArticleReport{outcome, error, bytes, rtt, std::move(reply)});
}

Awaitable<FetchResult> FetchArticlesImpl(NntpClient& client, ArticleDecoder& decoder, PipelineWindow& pipeline,
										 FetchOptions options)
{
	FetchResult result;
	std::deque<InFlight> inFlight;
	std::vector<std::string_view> outbound;
	const BodyCommand command = options.rawMode ? BodyCommand::Article : BodyCommand::Body;

	ArticleDeadline deadline([&client](auto cap) { client.SetReadCap(cap); });
	const auto sessionError = [&deadline](Error error) { return deadline.Expired() ? Error::Timeout : error; };
	// A session error ends the session. The articles in flight are not settled here: the owner decides them from the
	// error, and a cancel is decided the same way.
	const auto failSession = [&](Error error, const ServerReply& reply = {})
	{
		result.error = sessionError(error);
		result.reply = reply;
	};

	bool awaitingFirstStatus = true;
	// End of the previous body of this session: the wire is busy when the next status line came before it.
	std::optional<std::chrono::steady_clock::time_point> prevBodyEnd;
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
			co_return result;
		}
		if (inFlight.empty())
		{
			break;
		}

		const InFlight sent = inFlight.front();
		const ArticleRequest request = sent.article.request;
		const auto articleStart = std::chrono::steady_clock::now();
		const auto sinceSent = [&sent]
		{
			return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
																		 sent.sentAt);
		};
		const auto articleRtt = [&articleStart]
		{
			return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
																		 articleStart);
		};
		// An expiry that no read has reported yet still aborted the connection: the session ends as a timeout here, and
		// the request that would start now is not sent on it.
		if (deadline.Expired())
		{
			failSession(Error::Timeout);
			co_return result;
		}
		// The status line gets its own budget when one is set, so a silent server ends the wait early. The body gets
		// the whole article deadline once the status line has arrived, unless the budget already expired: then the
		// connection is aborted and the restart must not clear the expiry.
		// The status budget is measured, so it can exceed the article budget: the clamp keeps it from extending it. A zero
		// article budget clamps it to zero, which Start reads as no budget.
		const std::optional<std::chrono::milliseconds> budget =
			options.statusBudget ? options.statusBudget() : std::nullopt;
		deadline.Start(budget ? std::min(*budget, options.articleDeadline) : options.articleDeadline);
		const auto readStart = std::chrono::steady_clock::now();
		const auto status = co_await client.ReadBodyStatus(request.messageId, command);
		const auto statusAt = std::chrono::steady_clock::now();
		// Taken for every article: a body that is not Ok leaves no predecessor, so the next Ok body starts a fresh gap.
		const auto prev = std::exchange(prevBodyEnd, std::nullopt);
		const bool firstCommand = awaitingFirstStatus;
		awaitingFirstStatus = false;
		inFlight.pop_front();
		// A 430 or a 500 is also a status line: a healthy answer, so its wait is a sample too.
		const bool statusArrived = !status.has_error() || IsArticleMissing(status.error()) ||
								   IsPipeliningRejected(status.error()) || status.error() == Error::NntpSyntaxError;
		if (statusArrived)
		{
			if (options.onStatusWait)
			{
				options.onStatusWait(articleRtt());
			}
			if (budget && !deadline.Expired())
			{
				deadline.Start(options.articleDeadline);
			}
		}

		if (status.has_error())
		{
			const Error error = status.error();
			if (firstCommand && options.reusedSession && !deadline.Expired() && client.LostBeforeReply(error))
			{
				result.idleLost = true;
				result.error = error;
				co_return result;
			}
			if (IsArticleMissing(error))
			{
				++result.notFound;
				co_await Settle(options, deadline, ArticleOutcome::NotFound, error, 0, sinceSent(), client.LastReply());
				continue;
			}
			if (error == Error::NntpSyntaxError)
			{
				// The connection keeps its window: the next request on it is still pipelined.
				++result.failed;
				co_await Settle(options, deadline, ArticleOutcome::Failed, error, 0, sinceSent(), client.LastReply());
				continue;
			}
			if (IsPipeliningRejected(error))
			{
				++result.failed;
				// A pipelined 500 blames the pipeline, so its article is refused (not charged) and the server decides
				// whether to stop pipelining. The window is not shrunk here: the requests in flight are still answered. A lone 500 may be about the article, so it is charged and this connection
				// goes sequential.
				result.pipeliningRejected = result.pipeliningRejected || sent.pipelined;
				if (sent.pipelined)
				{
					co_await Settle(options, deadline, ArticleOutcome::Refused, error, 0, {});
				}
				else
				{
					co_await Settle(options, deadline, ArticleOutcome::Pending, error, 0, {}, client.LastReply());
					pipeline.DisablePipelining();
				}
				continue;
			}
			failSession(error, client.LastReply());
			co_return result;
		}

		const FormatDecision format = co_await DetectBodyFormat(client, options.rawMode);
		if (format.error != Error::None)
		{
			failSession(format.error);
			co_return result;
		}
		if (format.emptyBody)
		{
			detail("Article %.*s failed, no binary data found: server returned an empty body",
				   (int)request.messageId.size(), request.messageId.data());
			client.FinishBody();
			++result.failed;
			co_await Settle(options, deadline, ArticleOutcome::Failed, Error::ProtocolViolation, 0, sinceSent());
			continue;
		}

		decoder.Create(format.format, options.crcCheck);
		const BodyResult body = co_await ReadArticleBody(client, decoder, *sent.article.sink, request, options, deadline);
		if (body.sessionError != Error::None)
		{
			failSession(body.sessionError);
			co_return result;
		}
		if (body.failed)
		{
			++result.failed;
			co_await Settle(options, deadline, ArticleOutcome::Failed, body.error, body.bytes, sinceSent());
			continue;
		}
		++result.completed;
		result.pipelinedCompleted += sent.pipelined ? 1 : 0;
		const auto bodyEnd = std::chrono::steady_clock::now();
		ArticleReport report{ArticleOutcome::Ok, Error::None, body.bytes, sinceSent()};
		report.meta = decoder.Meta();
		report.wire = MakeWireSample(WireTimes{sent.sentAt, readStart, statusAt, bodyEnd, prev, firstCommand});
		prevBodyEnd = bodyEnd;
		deadline.Pause();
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
