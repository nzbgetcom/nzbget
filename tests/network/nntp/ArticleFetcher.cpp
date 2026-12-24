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

#include <boost/test/unit_test.hpp>

#include <boost/asio/basic_streambuf.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/read_until.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/write.hpp>

#include <array>
#include <istream>

#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../TestSupport.h"
#include "daemon/network/Dial.h"
#include "daemon/network/TcpTransport.h"

#include "ArticleFetcher.h"
#include "ArticleSink.h"
#include "ConnectionSlot.h"
#include "UuFixtures.h"
#include "YencFixtures.h"

BOOST_AUTO_TEST_SUITE(NetworkTest)

using namespace network;
using namespace network::nntp;
using namespace yenc_fixtures;
using namespace std::chrono_literals;

// A cancel is one fact for the queue: it is an outcome or an error, and never a requeue.
BOOST_AUTO_TEST_CASE(ArticleReport_IsCanceledByOutcomeOrError)
{
	ArticleReport canceledOutcome;
	canceledOutcome.outcome = ArticleOutcome::Canceled;
	BOOST_CHECK(canceledOutcome.IsCanceled());

	ArticleReport canceledError;
	canceledError.outcome = ArticleOutcome::Failed;
	canceledError.error = Error::Canceled;
	BOOST_CHECK(canceledError.IsCanceled());

	ArticleReport timedOut;
	timedOut.outcome = ArticleOutcome::Failed;
	timedOut.error = Error::Timeout;
	BOOST_CHECK(!timedOut.IsCanceled());
}

namespace
{

class CountingSink final : public ArticleSink
{
public:
	Awaitable<Result<void>> Begin(const ArticleMeta&, int64_t) override { co_return Result<void>{}; }
	Awaitable<Result<void>> Write(std::span<const char> data) override
	{
		bytes += data.size();
		co_return Result<void>{};
	}
	Awaitable<Result<void>> End(const ArticleMeta&) override { co_return Result<void>{}; }
	Awaitable<void> Close(bool) override { co_return; }

	size_t bytes{0};
};

// Answers one BODY request with the pieces, pausing before each of them, then keeps the connection open.
Awaitable<void> Trickle(tcp::acceptor& acceptor, std::vector<std::string> pieces, std::chrono::milliseconds pause)
{
	tcp::socket socket = co_await acceptor.async_accept(asio::use_awaitable);
	std::array<char, 256> request;
	co_await socket.async_read_some(asio::buffer(request), asio::use_awaitable);
	SteadyTimer timer(co_await asio::this_coro::executor);
	for (const std::string& piece : pieces)
	{
		timer.expires_after(pause);
		co_await timer.async_wait(asio::use_awaitable);
		ErrorCode ec;
		co_await asio::async_write(socket, asio::buffer(piece), asio::redirect_error(asio::use_awaitable, ec));
		if (ec)
		{
			co_return;
		}
	}
	// Silent until the client gives up and closes.
	ErrorCode ec;
	co_await socket.async_read_some(asio::buffer(request), asio::redirect_error(asio::use_awaitable, ec));
}

struct Fetched
{
	FetchResult result;
	size_t bytes{0};
};

Fetched FetchTrickled(std::vector<std::string> pieces, std::chrono::milliseconds pause,
					  std::chrono::milliseconds idleTimeout)
{
	asio::io_context ctx;
	tcp::acceptor acceptor(ctx, Loopback());
	asio::co_spawn(ctx, Trickle(acceptor, std::move(pieces), pause), asio::detached);

	network::Options transportOptions = TestOptions();
	transportOptions.readTimeout = idleTimeout;
	auto transport = std::make_shared<TcpTransport>(ctx.get_executor(), transportOptions);
	CountingSink sink;
	Fetched fetched;

	const auto fetch = [&]() -> Awaitable<void>
	{
		BOOST_REQUIRE((co_await transport->Connect(acceptor.local_endpoint())).has_value());
		NntpClient client(transport);
		ConnectionSlot slot;
		bool sent = false;
		FetchOptions options;
		options.next = [&]() -> std::optional<NextArticle>
		{
			if (std::exchange(sent, true))
			{
				return std::nullopt;
			}
			return NextArticle{{.messageId = "<a@x>"}, &sink};
		};
		options.settled = [](ArticleReport&&) -> Awaitable<void> { co_return; };
		fetched.result = co_await FetchArticles(client, slot.Decoder(), slot.Pipeline(), std::move(options));
		co_await transport->Close();
	};
	RunBlocking(ctx, fetch());
	fetched.bytes = sink.bytes;
	return fetched;
}

} // namespace

// ArticleTimeout means no data: an article that keeps arriving is never dropped, however long it takes as a whole.
BOOST_AUTO_TEST_CASE(FetchArticles_SlowArticleOutlivesTheIdleTimeout)
{
	const std::string payload(600, 'x');
	const std::string article = "222 0 <a@x>\r\n" + MakeArticle(payload);
	std::vector<std::string> pieces;
	for (size_t at = 0; at < article.size(); at += article.size() / 8 + 1)
	{
		pieces.push_back(article.substr(at, article.size() / 8 + 1));
	}

	// Eight pieces 150 ms apart take 1.2 s, three times the 400 ms idle timeout, with no gap near it.
	const Fetched fetched = FetchTrickled(pieces, 150ms, 400ms);

	BOOST_CHECK(fetched.result.error == Error::None);
	BOOST_CHECK_EQUAL(fetched.result.completed, 1U);
	BOOST_CHECK_EQUAL(fetched.bytes, payload.size());
}

BOOST_AUTO_TEST_CASE(FetchArticles_SilentServerTimesOut)
{
	const Fetched fetched = FetchTrickled({}, 0ms, 200ms);

	BOOST_CHECK(fetched.result.error == Error::Timeout);
	BOOST_CHECK_EQUAL(fetched.result.completed, 0U);
}

// A cancel with requests in flight is the owner's decision: it must not be read as a loss that halves the depth.
BOOST_AUTO_TEST_CASE(FetchArticles_CancelDoesNotHalveDepth)
{
	asio::io_context ctx;
	tcp::acceptor acceptor(ctx, Loopback());
	asio::co_spawn(ctx, Trickle(acceptor, {}, 0ms), asio::detached);

	auto transport = std::make_shared<TcpTransport>(ctx.get_executor(), TestOptions());
	CountingSink sink;
	ConnectionSlot slot(LimitsFor(PipelineMode::Auto));
	// Grows the depth above its floor first: a halving at the minimum would show nothing.
	for (int i = 0; i < 6; ++i)
	{
		slot.Pipeline().Follow(slot.Pipeline().Depth());
		slot.Pipeline().RecordBody(10ms);
	}
	const size_t grown = slot.Pipeline().Depth();
	BOOST_REQUIRE_GT(grown, DEFAULT_PIPELINE_DEPTH);
	FetchResult result;
	size_t depth = 0;

	const auto cancelLater = [&]() -> Awaitable<void>
	{
		SteadyTimer timer(co_await asio::this_coro::executor);
		timer.expires_after(100ms);
		co_await timer.async_wait(asio::use_awaitable);
		transport->Cancel();
	};
	const auto fetch = [&]() -> Awaitable<void>
	{
		BOOST_REQUIRE((co_await transport->Connect(acceptor.local_endpoint())).has_value());
		NntpClient client(transport);
		FetchOptions options;
		options.next = [&]() -> std::optional<NextArticle> { return NextArticle{{.messageId = "<a@x>"}, &sink}; };
		options.settled = [](ArticleReport&&) -> Awaitable<void> { co_return; };
		asio::co_spawn(ctx, cancelLater(), asio::detached);
		result = co_await FetchArticles(client, slot.Decoder(), slot.Pipeline(), std::move(options));
		depth = slot.Pipeline().Depth();
		co_await transport->Close();
	};
	RunBlocking(ctx, fetch());

	BOOST_CHECK(result.error == Error::Canceled);
	BOOST_CHECK_EQUAL(depth, grown);
}

BOOST_AUTO_TEST_SUITE_END()
