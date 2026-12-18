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
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/use_future.hpp>
#include <boost/asio/write.hpp>

#include <array>
#include <istream>

#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "daemon/network/Dial.h"

#include "ArticleFetcher.h"
#include "ArticleSink.h"
#include "ConnectionSlot.h"
#include "UuFixtures.h"
#include "YencFixtures.h"

BOOST_AUTO_TEST_SUITE(ArticleFetcherSuite)

using namespace network;
using namespace network::nntp;
using namespace yenc_fixtures;
using namespace std::chrono_literals;

namespace
{

template <typename Awaitable> auto RunBlocking(asio::io_context& ctx, Awaitable&& awaitable)
{
	ctx.restart();
	auto future = asio::co_spawn(ctx, std::forward<Awaitable>(awaitable), asio::use_future);
	std::thread stopper{[&ctx, &future]
						{
							future.wait();
							ctx.stop();
						}};
	ctx.run();
	stopper.join();
	return future.get();
}

Options TestOptions()
{
	Options options;
	options.connectTimeout = 5s;
	options.readTimeout = 2s;
	options.writeTimeout = 2s;
	return options;
}

class MemorySink final : public ArticleSink
{
public:
	Awaitable<Result<void>> Begin(const ArticleMeta& meta, int64_t expectedOffset) override
	{
		++begins;
		name = meta.name;
		offset = meta.offset;
		this->expectedOffset = expectedOffset;
		current.clear();
		co_return Result<void>{};
	}

	Awaitable<Result<void>> Write(std::span<const char> data) override
	{
		current.append(data.data(), data.size());
		co_return Result<void>{};
	}

	Awaitable<void> Close(bool) override { co_return; }

	Awaitable<Result<void>> End(const ArticleMeta&) override
	{
		++ends;
		articles.push_back(current);
		co_return Result<void>{};
	}

	std::string name;
	int64_t offset{0};
	int64_t expectedOffset{0};
	size_t begins{0};
	size_t ends{0};
	std::string current;
	std::vector<std::string> articles;
};

/// Runs FetchArticles over a fixed batch, the way a session pulls it: requests go out in order, each sink is closed
/// when its article settles, and reports[i] describes requests[i]. An article left undecided takes the session's
/// error, and the first of them the server's reply, as the owner decides it.
Awaitable<FetchResult> FetchBatch(NntpClient& client, ArticleDecoder& decoder, PipelineWindow& pipeline,
								  std::span<ArticleSink* const> sinks, std::span<const ArticleRequest> requests,
								  FetchOptions options = {}, std::span<ArticleReport> reports = {})
{
	size_t pulled = 0;
	size_t settled = 0;
	options.next = [&]() -> std::optional<NextArticle>
	{
		if (pulled >= requests.size())
		{
			return std::nullopt;
		}
		const size_t index = pulled++;
		return NextArticle{requests[index], sinks[index]};
	};
	options.settled = [&](ArticleReport&& report) -> Awaitable<void>
	{
		const size_t index = settled++;
		const bool success = report.outcome == ArticleOutcome::Ok;
		if (index < reports.size())
		{
			reports[index] = report;
		}
		co_await sinks[index]->Close(success);
	};
	FetchResult result = co_await network::nntp::FetchArticles(client, decoder, pipeline, std::move(options));
	for (size_t index = settled; index < pulled; ++index)
	{
		co_await sinks[index]->Close(false);
	}
	for (size_t index = settled; index < reports.size(); ++index)
	{
		reports[index].outcome = result.error == Error::Canceled ? ArticleOutcome::Canceled : ArticleOutcome::Pending;
		reports[index].error = result.error;
		if (index == settled)
		{
			reports[index].reply = result.reply;
		}
	}
	co_return result;
}

Awaitable<FetchResult> FetchBatch(NntpClient& client, ArticleDecoder& decoder, PipelineWindow& pipeline,
								  ArticleSink& sink, std::span<const ArticleRequest> requests, FetchOptions options = {},
								  std::span<ArticleReport> reports = {})
{
	// The vector lives in this frame, which stays suspended until the batch has finished.
	const std::vector<ArticleSink*> sinks(requests.size(), &sink);
	co_return co_await FetchBatch(client, decoder, pipeline, std::span<ArticleSink* const>(sinks), requests, options,
								  reports);
}

/// Writes take 600 ms each: the article deadline must not count this time.
class SlowSink final : public ArticleSink
{
public:
	Awaitable<Result<void>> Begin(const ArticleMeta&, int64_t) override { co_return Result<void>{}; }

	Awaitable<Result<void>> Write(std::span<const char>) override
	{
		asio::steady_timer timer(co_await asio::this_coro::executor);
		timer.expires_after(600ms);
		co_await timer.async_wait(asio::use_awaitable);
		co_return Result<void>{};
	}

	Awaitable<Result<void>> End(const ArticleMeta&) override { co_return Result<void>{}; }
	Awaitable<void> Close(bool) override { co_return; }
};

/// Fails the first Write to check that a mid-body sink error is an article error, not a
/// session error, and that nothing reaches End for that article.
class FailingSink final : public ArticleSink
{
public:
	Awaitable<Result<void>> Begin(const ArticleMeta&, int64_t) override { co_return Result<void>{}; }

	Awaitable<Result<void>> Write(std::span<const char>) override
	{
		if (!failed)
		{
			failed = true;
			co_return Error::LocalFailure;
		}
		co_return Result<void>{};
	}

	Awaitable<void> Close(bool) override { co_return; }

	Awaitable<Result<void>> End(const ArticleMeta&) override
	{
		++ends;
		co_return Result<void>{};
	}

	bool failed{false};
	size_t ends{0};
};

/// Simulates an allocation failure inside the sink, the only exception FetchArticles converts.
class ThrowingSink final : public ArticleSink
{
public:
	Awaitable<Result<void>> Begin(const ArticleMeta&, int64_t) override { co_return Result<void>{}; }

	Awaitable<Result<void>> Write(std::span<const char>) override
	{
		throw std::bad_alloc();
		co_return Result<void>{};
	}

	Awaitable<void> Close(bool) override { co_return; }

	Awaitable<Result<void>> End(const ArticleMeta&) override { co_return Result<void>{}; }
};

constexpr std::string_view GREETING = "200 nzbget test ready\r\n";

/// Multipart article whose =ybegin size= carries the part size, as some encoders post it.
std::string PartArticle(std::string_view messageId, const std::string& payload, int64_t begin)
{
	const int64_t end = begin + static_cast<int64_t>(payload.size()) - 1;
	return "222 0 " + std::string(messageId) +
		   "\r\n=ybegin part=2 total=2 line=128 size=" + std::to_string(payload.size()) +
		   " name=test.bin\r\n=ypart begin=" + std::to_string(begin) + " end=" + std::to_string(end) + "\r\n" +
		   EncodeYenc(payload) + "=yend size=" + std::to_string(payload.size()) +
		   " part=2 pcrc32=" + CrcHex(Crc32Of(payload)) + "\r\n.\r\n";
}

/// Multipart article whose =ybegin size= is the whole file (as most encoders post it), with the first part of it.
std::string WholeFileMultipartArticle(std::string_view messageId, const std::string& payload, int64_t fileSize)
{
	return "222 0 " + std::string(messageId) +
		   "\r\n=ybegin part=1 total=137 line=128 size=" + std::to_string(fileSize) +
		   " name=test.bin\r\n=ypart begin=1 end=" + std::to_string(payload.size()) + "\r\n" + EncodeYenc(payload) +
		   "=yend size=" + std::to_string(payload.size()) + " part=1 pcrc32=" + CrcHex(Crc32Of(payload)) + "\r\n.\r\n";
}

std::string ArticleReply(std::string_view messageId, const std::string& payload, uint32_t crc, bool multipart = false)
{
	return "222 0 " + std::string(messageId) + "\r\n" + MakeArticle(payload, 1, crc, multipart);
}

struct ReplyGroup
{
	size_t requests;
	std::vector<std::string> replies;
};

struct Trace
{
	std::vector<std::string> lines;
};

/// Reads one request line and removes it from the buffer. Without the removal
/// async_read_until would keep reporting the same line.
asio::awaitable<std::string> ReadRequestLine(tcp::socket& socket, asio::streambuf& input)
{
	co_await asio::async_read_until(socket, input, '\n', asio::use_awaitable);
	std::istream stream(&input);
	std::string line;
	std::getline(stream, line);
	if (!line.empty() && line.back() == '\r')
	{
		line.pop_back();
	}
	co_return line;
}

/// Keeps the socket open after the last reply: closing right after a write lets a
/// reset cut the reply off before the client reads it.
asio::awaitable<void> HoldOpen(tcp::socket& socket)
{
	boost::system::error_code error;
	asio::steady_timer timer(socket.get_executor(), 2s);
	co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, error));
}

/// Answers each group only after all of its request lines have arrived.
asio::awaitable<void> RunGroups(tcp::acceptor& acceptor, std::vector<ReplyGroup> groups, std::shared_ptr<Trace> trace)
{
	try
	{
		boost::system::error_code error;
		tcp::socket socket = co_await acceptor.async_accept(asio::redirect_error(asio::use_awaitable, error));
		if (error)
		{
			co_return;
		}
		co_await asio::async_write(socket, asio::buffer(GREETING), asio::use_awaitable);

		asio::streambuf input;
		for (const ReplyGroup& group : groups)
		{
			for (size_t i = 0; i < group.requests; ++i)
			{
				trace->lines.push_back(co_await ReadRequestLine(socket, input));
			}
			for (const std::string& reply : group.replies)
			{
				co_await asio::async_write(socket, asio::buffer(reply), asio::use_awaitable);
			}
		}
		co_await HoldOpen(socket);
	}
	catch (const boost::system::system_error&)
	{
	}
}

/// Reads the initial window, then requires the next request to arrive before each
/// further reply. A batch-and-wait client would time out here.
asio::awaitable<void> RunSliding(tcp::acceptor& acceptor, std::vector<std::string> replies,
								 std::shared_ptr<Trace> trace)
{
	try
	{
		boost::system::error_code error;
		tcp::socket socket = co_await acceptor.async_accept(asio::redirect_error(asio::use_awaitable, error));
		if (error)
		{
			co_return;
		}
		co_await asio::async_write(socket, asio::buffer(GREETING), asio::use_awaitable);

		asio::streambuf input;
		// The first two requests must arrive before any reply: that is the initial window.
		trace->lines.push_back(co_await ReadRequestLine(socket, input));
		trace->lines.push_back(co_await ReadRequestLine(socket, input));
		for (size_t i = 0; i < replies.size(); ++i)
		{
			if (i >= 2)
			{
				trace->lines.push_back(co_await ReadRequestLine(socket, input));
			}
			co_await asio::async_write(socket, asio::buffer(replies[i]), asio::use_awaitable);
		}
		co_await HoldOpen(socket);
	}
	catch (const boost::system::system_error&)
	{
	}
}

/// Answers the first request with reply, then closes the connection on the second one: a loss after a reply.
asio::awaitable<void> RunAnswerThenDrop(tcp::acceptor& acceptor, std::string reply, std::shared_ptr<Trace> trace)
{
	try
	{
		boost::system::error_code error;
		tcp::socket socket = co_await acceptor.async_accept(asio::redirect_error(asio::use_awaitable, error));
		if (error)
		{
			co_return;
		}
		co_await asio::async_write(socket, asio::buffer(GREETING), asio::use_awaitable);
		asio::streambuf input;
		trace->lines.push_back(co_await ReadRequestLine(socket, input));
		co_await asio::async_write(socket, asio::buffer(reply), asio::use_awaitable);
		trace->lines.push_back(co_await ReadRequestLine(socket, input));
		socket.close();
	}
	catch (const boost::system::system_error&)
	{
	}
}

/// Reads the first request and closes the connection without answering it: a session the server dropped while idle.
asio::awaitable<void> RunDropAfterRequest(tcp::acceptor& acceptor, std::shared_ptr<Trace> trace)
{
	try
	{
		boost::system::error_code error;
		tcp::socket socket = co_await acceptor.async_accept(asio::redirect_error(asio::use_awaitable, error));
		if (error)
		{
			co_return;
		}
		co_await asio::async_write(socket, asio::buffer(GREETING), asio::use_awaitable);
		asio::streambuf input;
		trace->lines.push_back(co_await ReadRequestLine(socket, input));
		socket.close();
	}
	catch (const boost::system::system_error&)
	{
	}
}

/// Answers one request with head at once and tail after a pause: a body that stalls after its status line.
asio::awaitable<void> RunPaused(tcp::acceptor& acceptor, std::string head, std::string tail,
								std::chrono::milliseconds pause, std::shared_ptr<Trace> trace)
{
	try
	{
		boost::system::error_code error;
		tcp::socket socket = co_await acceptor.async_accept(asio::redirect_error(asio::use_awaitable, error));
		if (error)
		{
			co_return;
		}
		co_await asio::async_write(socket, asio::buffer(GREETING), asio::use_awaitable);
		asio::streambuf input;
		trace->lines.push_back(co_await ReadRequestLine(socket, input));
		co_await asio::async_write(socket, asio::buffer(head), asio::use_awaitable);
		asio::steady_timer timer(socket.get_executor(), pause);
		co_await timer.async_wait(asio::use_awaitable);
		co_await asio::async_write(socket, asio::buffer(tail), asio::use_awaitable);
		co_await HoldOpen(socket);
	}
	catch (const boost::system::system_error&)
	{
	}
}

struct Fixture
{
	asio::io_context ctx;
	tcp::acceptor acceptor{ctx, tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0)};

	tcp::endpoint Endpoint() { return acceptor.local_endpoint(); }

	std::shared_ptr<Trace> trace = std::make_shared<Trace>();

	void Serve(std::vector<ReplyGroup> groups)
	{
		asio::co_spawn(ctx, RunGroups(acceptor, std::move(groups), trace), asio::detached);
	}

	void ServeSliding(std::vector<std::string> replies)
	{
		asio::co_spawn(ctx, RunSliding(acceptor, std::move(replies), trace), asio::detached);
	}

	void ServePaused(std::string head, std::string tail, std::chrono::milliseconds pause)
	{
		asio::co_spawn(ctx, RunPaused(acceptor, std::move(head), std::move(tail), pause, trace), asio::detached);
	}
	void ServeDropAfterRequest()
	{
		asio::co_spawn(ctx, RunDropAfterRequest(acceptor, trace), asio::detached);
	}
	void ServeAnswerThenDrop(std::string reply)
	{
		asio::co_spawn(ctx, RunAnswerThenDrop(acceptor, std::move(reply), trace), asio::detached);
	}
};

/// Dials a fixed endpoint: the test stand-in for the host-resolving connector.
class EndpointConnector final : public Connector
{
public:
	explicit EndpointConnector(tcp::endpoint endpoint) : m_endpoint(endpoint) {}

	Awaitable<Result<std::shared_ptr<Transport>>> Connect() override
	{
		auto dialed = co_await Dial(co_await asio::this_coro::executor, Endpoints{m_endpoint}, TestOptions(), nullptr);
		if (dialed.has_error())
		{
			co_return dialed.error();
		}
		co_return std::shared_ptr<Transport>(std::move(dialed.value()));
	}

private:
	tcp::endpoint m_endpoint;
};

Awaitable<SessionOutcome> OpenSlot(ConnectionSlot& slot, tcp::endpoint endpoint)
{
	EndpointConnector connector(endpoint);
	co_return co_await slot.Open(connector, "", "", std::chrono::milliseconds{5000});
}

asio::awaitable<void> FetchOneArticle(Fixture& fixture)
{
	const std::string payload = MakePayload();
	fixture.Serve({{1, {ArticleReply("<a1>", payload, Crc32Of(payload))}}});

	ConnectionSlot slot(4);
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}

	MemorySink sink;
	const ArticleRequest requests[] = {{"<a1>", 0}};
	ArticleReport report[1];
	const FetchResult result =
		co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, requests, {}, report);

	BOOST_CHECK_EQUAL(result.completed, 1u);
	BOOST_CHECK_EQUAL(result.notFound, 0u);
	BOOST_CHECK_EQUAL(result.failed, 0u);
	BOOST_CHECK(result.error == Error::None);
	BOOST_REQUIRE_EQUAL(sink.articles.size(), 1u);
	BOOST_CHECK_EQUAL(sink.articles[0], payload);
	BOOST_CHECK_EQUAL(sink.name, "test.bin");
	BOOST_CHECK_EQUAL(sink.begins, 1u);
	BOOST_CHECK_EQUAL(sink.ends, 1u);
	// The report carries the decoded metadata so the queue can place and name the article.
	BOOST_CHECK(report[0].outcome == ArticleOutcome::Ok);
	BOOST_CHECK_EQUAL(report[0].meta.name, "test.bin");
	BOOST_CHECK_EQUAL(report[0].meta.size, static_cast<int64_t>(payload.size()));
	BOOST_CHECK_EQUAL(report[0].meta.offset, 0);
}

/// The default slot keeps one request in flight and never grows the window on success.
asio::awaitable<void> FetchWithWindowOne(Fixture& fixture)
{
	const std::string payload = MakePayload();
	const uint32_t crc = Crc32Of(payload);
	fixture.Serve({
		{1, {ArticleReply("<w1>", payload, crc)}},
		{1, {ArticleReply("<w2>", payload, crc)}},
		{1, {ArticleReply("<w3>", payload, crc)}},
	});

	ConnectionSlot slot;
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}
	BOOST_CHECK_EQUAL(slot.Pipeline().Window(), 1u);

	MemorySink sink;
	const ArticleRequest requests[] = {{"<w1>", 0}, {"<w2>", 0}, {"<w3>", 0}};
	const FetchResult result = co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, requests);

	BOOST_CHECK_EQUAL(result.completed, 3u);
	BOOST_CHECK(result.error == Error::None);
	BOOST_CHECK_EQUAL(slot.Pipeline().Window(), 1u);
	const std::vector<std::string> expected = {"BODY <w1>", "BODY <w2>", "BODY <w3>"};
	BOOST_CHECK(fixture.trace->lines == expected);
}

/// A failed dial must not replace the session that is already open.
asio::awaitable<void> ReopenFailureKeepsSession(Fixture& fixture)
{
	const std::string payload = MakePayload();
	fixture.Serve({{1, {ArticleReply("<k1>", payload, Crc32Of(payload))}}});

	ConnectionSlot slot;
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}
	NntpClient* const client = &slot.Client();

	tcp::acceptor closed(fixture.ctx, tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0));
	const tcp::endpoint closedEndpoint = closed.local_endpoint();
	closed.close();

	const auto reopened = co_await OpenSlot(slot, closedEndpoint);
	BOOST_CHECK(!reopened.Ok());
	BOOST_CHECK_EQUAL(&slot.Client(), client);
	BOOST_CHECK_EQUAL(slot.Pipeline().Window(), 1u);

	MemorySink sink;
	const ArticleRequest requests[] = {{"<k1>", 0}};
	const FetchResult result = co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, requests);
	BOOST_CHECK(result.error == Error::None);
	BOOST_CHECK_EQUAL(result.completed, 1u);
}

asio::awaitable<void> FetchSlidingWindow(Fixture& fixture)
{
	const std::string payload = MakePayload();
	const uint32_t crc = Crc32Of(payload);

	std::vector<std::string> ids;
	for (int i = 1; i <= 8; ++i)
	{
		ids.push_back("<s" + std::to_string(i) + ">");
	}
	std::vector<std::string> replies;
	std::vector<ArticleRequest> requests;
	replies.reserve(ids.size());
	requests.reserve(ids.size());
	for (const std::string& id : ids)
	{
		replies.push_back(ArticleReply(id, payload, crc, true));
		requests.push_back({id, 0});
	}
	fixture.ServeSliding(replies);

	ConnectionSlot slot(4);
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}
	// The depth is set by the server's load; successful articles do not change it.
	slot.Pipeline().Follow(4);

	MemorySink sink;
	const FetchResult result = co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, requests);

	BOOST_CHECK_EQUAL(result.completed, 8u);
	BOOST_CHECK_EQUAL(result.failed, 0u);
	BOOST_CHECK(result.error == Error::None);
	BOOST_CHECK_EQUAL(sink.articles.size(), 8u);
	BOOST_CHECK_EQUAL(slot.Pipeline().Window(), 4u);
	BOOST_REQUIRE_EQUAL(fixture.trace->lines.size(), 8u);
	for (size_t i = 0; i < ids.size(); ++i)
	{
		BOOST_CHECK_EQUAL(fixture.trace->lines[i], "BODY " + ids[i]);
	}
}

size_t Arrived(tcp::socket& socket, asio::streambuf& input) { return input.size() + socket.available(); }

/// Window 4: each reply frees one slot, and exactly one request follows it until the batch runs out.
/// Each reply is followed by a 50 ms wait, so a request sent early is seen as arrived bytes.
asio::awaitable<void> RunRefill(tcp::acceptor& acceptor, std::vector<std::string> replies)
{
	try
	{
		boost::system::error_code error;
		tcp::socket socket = co_await acceptor.async_accept(asio::redirect_error(asio::use_awaitable, error));
		if (error)
		{
			co_return;
		}
		co_await asio::async_write(socket, asio::buffer(GREETING), asio::use_awaitable);

		asio::streambuf input;
		constexpr size_t WINDOW = 4;
		for (size_t i = 0; i < WINDOW; ++i)
		{
			co_await ReadRequestLine(socket, input);
		}

		asio::steady_timer timer(socket.get_executor());
		for (size_t done = 1; done <= replies.size(); ++done)
		{
			co_await asio::async_write(socket, asio::buffer(replies[done - 1]), asio::use_awaitable);
			timer.expires_after(50ms);
			co_await timer.async_wait(asio::use_awaitable);
			// Eight articles, four in the first WINDOW: the refills after replies one to four are the last four.
			if (done <= replies.size() - WINDOW)
			{
				co_await ReadRequestLine(socket, input);
			}
			BOOST_CHECK_EQUAL(Arrived(socket, input), 0u);
		}
		co_await HoldOpen(socket);
	}
	catch (const boost::system::system_error&)
	{
	}
}

asio::awaitable<void> FetchRefillAfterEveryReply(Fixture& fixture)
{
	const std::string payload = MakePayload();
	const uint32_t crc = Crc32Of(payload);

	std::vector<std::string> ids;
	std::vector<std::string> replies;
	std::vector<ArticleRequest> requests;
	ids.reserve(8);
	replies.reserve(8);
	requests.reserve(8);
	for (int i = 1; i <= 8; ++i)
	{
		ids.push_back("<b" + std::to_string(i) + ">");
		replies.push_back(ArticleReply(ids.back(), payload, crc, true));
		requests.push_back({ids.back(), 0});
	}
	asio::co_spawn(fixture.ctx, RunRefill(fixture.acceptor, replies), asio::detached);

	auto connection = std::make_shared<Connection>(fixture.ctx.get_executor(), TestOptions(), nullptr);
	NntpClient client(connection);
	if (const auto connected = co_await connection->Connect(fixture.Endpoint()); connected.has_error())
	{
		BOOST_FAIL("connect failed");
		co_return;
	}
	if (const auto greeted = co_await client.ReadReply();
		greeted.has_error() || (greeted.value().code != 200 && greeted.value().code != 201))
	{
		BOOST_FAIL("greeting failed");
		co_return;
	}

	PipelineWindow pipeline(4, 4);
	ArticleDecoder decoder;
	MemorySink sink;
	const FetchResult result = co_await FetchBatch(client, decoder, pipeline, sink, requests);
	BOOST_CHECK_EQUAL(result.completed, 8u);
	BOOST_CHECK_EQUAL(result.failed, 0u);
	BOOST_CHECK(result.error == Error::None);
}

asio::awaitable<void> FetchNotFoundMidWindow(Fixture& fixture)
{
	const std::string payload = MakePayload();
	const uint32_t crc = Crc32Of(payload);
	fixture.Serve({
		{2, {ArticleReply("<n1>", payload, crc, true), "430 No such article found\r\n"}},
		{1, {ArticleReply("<n3>", payload, crc, true)}},
		{1, {ArticleReply("<n4>", payload, crc, true)}},
	});

	ConnectionSlot slot(3);
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}

	MemorySink sink;
	const ArticleRequest first[] = {{"<n1>", 0}, {"<n2>", 0}, {"<n3>", 0}};
	const FetchResult result = co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, first);
	BOOST_CHECK_EQUAL(result.completed, 2u);
	BOOST_CHECK_EQUAL(result.notFound, 1u);
	BOOST_CHECK_EQUAL(result.failed, 0u);
	BOOST_CHECK(result.error == Error::None);

	const ArticleRequest second[] = {{"<n4>", 0}};
	const FetchResult after = co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, second);
	BOOST_CHECK_MESSAGE(after.error == Error::None, "n4 error=" << static_cast<int>(after.error));
	BOOST_CHECK_EQUAL(after.completed, 1u);
	BOOST_CHECK_EQUAL(after.failed, 0u);
	BOOST_CHECK(after.error == Error::None);
	const std::vector<std::string> expected = {"BODY <n1>", "BODY <n2>", "BODY <n3>", "BODY <n4>"};
	BOOST_CHECK(fixture.trace->lines == expected);
}

asio::awaitable<void> FetchCrcMismatchKeepsSession(Fixture& fixture)
{
	const std::string payload = MakePayload();
	fixture.Serve({
		{1, {ArticleReply("<c1>", payload, 0xdeadbeef, true)}},
		{1, {ArticleReply("<c2>", payload, Crc32Of(payload), true)}},
	});

	ConnectionSlot slot(2);
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}

	MemorySink sink;
	const ArticleRequest bad[] = {{"<c1>", 0}};
	ArticleReport report[1];
	const FetchResult result =
		co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, bad, {}, report);
	BOOST_CHECK_EQUAL(result.completed, 0u);
	BOOST_CHECK_EQUAL(result.failed, 1u);
	BOOST_CHECK(result.error == Error::None);
	BOOST_CHECK(report[0].outcome == ArticleOutcome::Failed);
	BOOST_CHECK(report[0].error == Error::CrcMismatch);

	const ArticleRequest good[] = {{"<c2>", 0}};
	const FetchResult after = co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, good);
	BOOST_CHECK_EQUAL(after.completed, 1u);
	BOOST_CHECK_EQUAL(after.failed, 0u);
	BOOST_CHECK(after.error == Error::None);
	const std::vector<std::string> expected = {"BODY <c1>", "BODY <c2>"};
	BOOST_CHECK(fixture.trace->lines == expected);
}

asio::awaitable<void> FetchRejectedPipeliningKeepsSession(Fixture& fixture)
{
	const std::string payload = MakePayload();
	const uint32_t crc = Crc32Of(payload);
	fixture.Serve({
		{2, {ArticleReply("<r1>", payload, crc, true), "500 command not recognized\r\n"}},
		{1, {ArticleReply("<r3>", payload, crc, true)}},
	});

	ConnectionSlot slot(4);
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}

	MemorySink sink;
	const ArticleRequest first[] = {{"<r1>", 0}, {"<r2>", 0}};
	std::vector<ArticleReport> reports(2);
	const FetchResult result =
		co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, first, {}, reports);
	BOOST_CHECK_EQUAL(result.completed, 1u);
	BOOST_CHECK_EQUAL(result.failed, 1u);
	BOOST_CHECK(result.error == Error::None);
	BOOST_CHECK(result.pipeliningRejected);
	// One refusal does not pin the connection: the server-level count decides.
	BOOST_CHECK_GT(slot.Pipeline().Window(), 1u);
	// The refused article was not executed: it is reported as Refused, not as a failure to charge.
	BOOST_CHECK(reports[0].outcome == ArticleOutcome::Ok);
	BOOST_CHECK(reports[1].outcome == ArticleOutcome::Refused);

	const ArticleRequest second[] = {{"<r3>", 0}};
	const FetchResult after = co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, second);
	BOOST_CHECK_EQUAL(after.completed, 1u);
	BOOST_CHECK_EQUAL(after.failed, 0u);
	BOOST_CHECK(after.error == Error::None);
	const std::vector<std::string> expected = {"BODY <r1>", "BODY <r2>", "BODY <r3>"};
	BOOST_CHECK(fixture.trace->lines == expected);
}

/// Both requests of one batch reach the server before it answers, so a 500 on the first one is also a refusal of
/// pipelining: neither article is charged, and the connection keeps its window.
asio::awaitable<void> FetchFirstRefusalOfBatchIsNotCharged(Fixture& fixture)
{
	fixture.Serve({{2, {"500 command not recognized\r\n", "500 command not recognized\r\n"}}});

	ConnectionSlot slot(4);
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}
	slot.Pipeline().Follow(4);

	MemorySink sink;
	const ArticleRequest requests[] = {{"<f1>", 0}, {"<f2>", 0}};
	std::vector<ArticleReport> reports(2);
	co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, requests, {}, reports);
	BOOST_CHECK(reports[0].outcome == ArticleOutcome::Refused);
	BOOST_CHECK(reports[1].outcome == ArticleOutcome::Refused);
	BOOST_CHECK_EQUAL(slot.Pipeline().Window(), 4u);
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_FirstRefusalOfBatchIsNotCharged)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchFirstRefusalOfBatchIsNotCharged(fixture));
}

/// A 500 on a lone request says nothing about the server's pipelining: this connection goes sequential, but the
/// result does not mark the server.
asio::awaitable<void> FetchLoneRejectionDoesNotMarkServer(Fixture& fixture)
{
	fixture.Serve({{1, {"500 command not recognized\r\n"}}});

	ConnectionSlot slot(4);
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}

	MemorySink sink;
	const ArticleRequest requests[] = {{"<l1>", 0}};
	std::vector<ArticleReport> reports(1);
	const FetchResult result =
		co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, requests, {}, reports);
	BOOST_CHECK_EQUAL(result.failed, 1u);
	BOOST_CHECK(!result.pipeliningRejected);
	BOOST_CHECK_EQUAL(slot.Pipeline().Window(), 1u);
	// A lone refusal may be about the article itself, so its article stays Pending and is charged as before.
	BOOST_CHECK(reports[0].outcome == ArticleOutcome::Pending);
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_LoneRejectionDoesNotMarkServer)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchLoneRejectionDoesNotMarkServer(fixture));
}

/// Only a pipelined article shows that the server pipelines: a lone success does not count as pipelining.
asio::awaitable<void> FetchCountsOnlyPipelinedCompletions(Fixture& fixture)
{
	const std::string payload = MakePayload();
	const uint32_t crc = Crc32Of(payload);
	fixture.Serve({
		{1, {ArticleReply("<l1>", payload, crc, true)}},
		{2, {ArticleReply("<p1>", payload, crc, true), ArticleReply("<p2>", payload, crc, true)}},
	});

	ConnectionSlot slot(4);
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}

	MemorySink sink;
	const ArticleRequest lone[] = {{"<l1>", 0}};
	const FetchResult single = co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, lone);
	BOOST_CHECK_EQUAL(single.completed, 1u);
	BOOST_CHECK_EQUAL(single.pipelinedCompleted, 0u);

	const ArticleRequest pair[] = {{"<p1>", 0}, {"<p2>", 0}};
	const FetchResult batch = co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, pair);
	BOOST_CHECK_EQUAL(batch.completed, 2u);
	BOOST_CHECK_EQUAL(batch.pipelinedCompleted, 2u);
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_CountsOnlyPipelinedCompletions)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchCountsOnlyPipelinedCompletions(fixture));
}

/// 501 is a syntax error of one article (for example a malformed message-id), not a refusal of pipelining: the
/// connection keeps its window, and the article is charged as Failed, so it is not requeued as a refusal forever.
asio::awaitable<void> FetchSyntaxErrorKeepsPipelining(Fixture& fixture)
{
	const std::string payload = MakePayload();
	const uint32_t crc = Crc32Of(payload);
	fixture.Serve({
		{2, {ArticleReply("<s1>", payload, crc, true), "501 syntax error\r\n"}},
		{1, {ArticleReply("<s3>", payload, crc, true)}},
	});

	ConnectionSlot slot(4);
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}

	MemorySink sink;
	const ArticleRequest first[] = {{"<s1>", 0}, {"<s2>", 0}};
	std::vector<ArticleReport> reports(2);
	const FetchResult result =
		co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, first, {}, reports);
	BOOST_CHECK_EQUAL(result.completed, 1u);
	BOOST_CHECK_EQUAL(result.failed, 1u);
	BOOST_CHECK(reports[0].outcome == ArticleOutcome::Ok);
	BOOST_CHECK(reports[1].outcome == ArticleOutcome::Failed);
	BOOST_CHECK(reports[1].error == Error::NntpSyntaxError);
	BOOST_CHECK(!result.pipeliningRejected);
	BOOST_CHECK_GT(slot.Pipeline().Window(), 1u);

	const ArticleRequest second[] = {{"<s3>", 0}};
	const FetchResult after = co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, second);
	BOOST_CHECK_EQUAL(after.completed, 1u);
	const std::vector<std::string> expected = {"BODY <s1>", "BODY <s2>", "BODY <s3>"};
	BOOST_CHECK(fixture.trace->lines == expected);
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_SyntaxErrorKeepsPipelining)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchSyntaxErrorKeepsPipelining(fixture));
}

/// A lone 501 fails only its article: the window is raised first, so a pin to 1 would show.
asio::awaitable<void> FetchLoneSyntaxErrorKeepsWindow(Fixture& fixture)
{
	fixture.Serve({{1, {"501 syntax error\r\n"}}});

	ConnectionSlot slot(4);
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}
	slot.Pipeline().Follow(4);

	MemorySink sink;
	const ArticleRequest requests[] = {{"<l1>", 0}};
	std::vector<ArticleReport> reports(1);
	const FetchResult result =
		co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, requests, {}, reports);
	BOOST_CHECK_EQUAL(result.failed, 1u);
	BOOST_CHECK(reports[0].outcome == ArticleOutcome::Failed);
	BOOST_CHECK(reports[0].error == Error::NntpSyntaxError);
	BOOST_CHECK_EQUAL(slot.Pipeline().Window(), 4u);
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_LoneSyntaxErrorKeepsWindow)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchLoneSyntaxErrorKeepsWindow(fixture));
}

/// Zero expectation fields are unknown and not checked; a multipart part whose =ybegin size= is the part size is
/// accepted.
asio::awaitable<void> FetchAcceptsUnknownExpectations(Fixture& fixture)
{
	const std::string payload = MakePayload();
	const uint32_t crc = Crc32Of(payload);
	fixture.Serve({{2, {ArticleReply("<u1>", payload, crc, true), ArticleReply("<u2>", payload, crc)}}});

	ConnectionSlot slot(2);
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}

	const auto size = static_cast<int64_t>(payload.size());
	MemorySink sink;
	const ArticleRequest requests[] = {{"<u1>", 0, {size, {}, 0}}, {"<u2>", 0, {}}};
	const FetchResult result = co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, requests);

	BOOST_CHECK_EQUAL(result.completed, 2u);
	BOOST_CHECK_EQUAL(result.failed, 0u);
	BOOST_CHECK(result.error == Error::None);
	BOOST_CHECK_EQUAL(sink.ends, 2u);
}

/// Each request gets its own final outcome: ok, 430, CRC mismatch, ok.
asio::awaitable<void> FetchReportsOutcomePerArticle(Fixture& fixture)
{
	const std::string payload = MakePayload();
	const uint32_t crc = Crc32Of(payload);
	fixture.ServeSliding({ArticleReply("<o1>", payload, crc), "430 No such article found\r\n",
						  ArticleReply("<o3>", payload, 0xdeadbeef, true), ArticleReply("<o4>", payload, crc)});

	ConnectionSlot slot(4);
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}

	MemorySink sink;
	const ArticleRequest requests[] = {{"<o1>", 0}, {"<o2>", 0}, {"<o3>", 0}, {"<o4>", 0}};
	std::array<ArticleReport, 4> reports{};
	const FetchResult result =
		co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, requests, {}, reports);

	BOOST_CHECK(result.error == Error::None);
	BOOST_CHECK(reports[0].outcome == ArticleOutcome::Ok);
	BOOST_CHECK(reports[0].bytes == static_cast<int64_t>(payload.size()));
	BOOST_CHECK(reports[1].outcome == ArticleOutcome::NotFound);
	BOOST_CHECK(reports[1].error == Error::NntpArticleNotFound);
	BOOST_CHECK_EQUAL(reports[1].reply.code, 430);
	BOOST_CHECK_EQUAL(reports[1].reply.text, "No such article found");
	BOOST_CHECK(reports[2].outcome == ArticleOutcome::Failed);
	BOOST_CHECK(reports[2].error == Error::CrcMismatch);
	BOOST_CHECK(reports[3].outcome == ArticleOutcome::Ok);
}

/// A session error leaves the article it hit and every later one Pending, so the caller can requeue them.
asio::awaitable<void> FetchLeavesPendingAfterSessionError(Fixture& fixture)
{
	const std::string payload = MakePayload();
	fixture.ServeSliding({ArticleReply("<p1>", payload, Crc32Of(payload)), "502 service unavailable\r\n",
						  ArticleReply("<p3>", payload, Crc32Of(payload))});

	ConnectionSlot slot(4);
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}

	MemorySink sink;
	const ArticleRequest requests[] = {{"<p1>", 0}, {"<p2>", 0}, {"<p3>", 0}};
	std::array<ArticleReport, 3> reports{};
	const FetchResult result =
		co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, requests, {}, reports);

	BOOST_CHECK(result.error != Error::None);
	BOOST_CHECK(reports[0].outcome == ArticleOutcome::Ok);
	BOOST_CHECK(reports[1].outcome == ArticleOutcome::Pending);
	BOOST_CHECK(reports[2].outcome == ArticleOutcome::Pending);
	// The article that hit the session error carries the server's own answer, so its log line has a reason.
	BOOST_CHECK(reports[1].error == Error::NntpPermissionDenied);
	BOOST_CHECK_EQUAL(reports[1].reply.code, 502);
	BOOST_CHECK_EQUAL(reports[1].reply.text, "service unavailable");
	// The article already sent behind it is requeued with the same reason, not with none.
	BOOST_CHECK(reports[2].error == Error::NntpPermissionDenied);
}

/// A range already written for the file rejects an article that covers the same bytes.
asio::awaitable<void> FetchRejectsOverlappingCommittedRange(Fixture& fixture)
{
	const std::string payload = MakePayload();
	fixture.Serve({{1, {ArticleReply("<r1>", payload, Crc32Of(payload))}}});

	ConnectionSlot slot(4);
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}

	MemorySink sink;
	WrittenRanges written;
	written.Add(0, 100);
	const ArticleExpectation expect{static_cast<int64_t>(payload.size()), &written,
									static_cast<int64_t>(payload.size()) * 2};
	const ArticleRequest requests[] = {{"<r1>", 0, expect}};
	std::array<ArticleReport, 1> reports{};
	const FetchResult result =
		co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, requests, {}, reports);

	BOOST_CHECK(result.error == Error::None);
	BOOST_CHECK_EQUAL(result.failed, 1u);
	BOOST_CHECK(reports[0].outcome == ArticleOutcome::Failed);
	BOOST_CHECK(reports[0].error == Error::ArticleMismatch);
	BOOST_CHECK_EQUAL(sink.begins, 0u);
}

/// A header file size above the NZB bound is rejected before the sink can allocate for it.
asio::awaitable<void> FetchRejectsFileLargerThanNzbBound(Fixture& fixture)
{
	const std::string payload = MakePayload();
	fixture.Serve({{1, {ArticleReply("<r1>", payload, Crc32Of(payload))}}});

	ConnectionSlot slot(4);
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}

	MemorySink sink;
	const ArticleExpectation expect{static_cast<int64_t>(payload.size()), {}, static_cast<int64_t>(payload.size()) - 1};
	const ArticleRequest requests[] = {{"<r1>", 0, expect}};
	std::array<ArticleReport, 1> reports{};
	const FetchResult result =
		co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, requests, {}, reports);

	BOOST_CHECK(result.error == Error::None);
	BOOST_CHECK_EQUAL(result.failed, 1u);
	BOOST_CHECK(reports[0].outcome == ArticleOutcome::Failed);
	BOOST_CHECK(reports[0].error == Error::ArticleMismatch);
	BOOST_CHECK_EQUAL(sink.begins, 0u);
}

/// A multipart header whose whole file is larger than the NZB file is another file's part, even though its =ypart
/// range fits the NZB bound.
asio::awaitable<void> FetchRejectsMultipartFileLargerThanNzbBound(Fixture& fixture, int64_t fileSize)
{
	const std::string payload = MakePayload();
	fixture.Serve({{1, {WholeFileMultipartArticle("<m5>", payload, fileSize)}}});

	ConnectionSlot slot(4);
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}

	MemorySink sink;
	const ArticleExpectation expect{static_cast<int64_t>(payload.size()), {}, 7941607};
	const ArticleRequest requests[] = {{"<m5>", 0, expect}};
	std::array<ArticleReport, 1> reports{};
	const FetchResult result =
		co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, requests, {}, reports);

	BOOST_CHECK(result.error == Error::None);
	BOOST_CHECK_EQUAL(result.failed, 1u);
	BOOST_CHECK(reports[0].outcome == ArticleOutcome::Failed);
	BOOST_CHECK(reports[0].error == Error::ArticleMismatch);
	BOOST_CHECK_EQUAL(sink.begins, 0u);
}

/// A multipart header whose whole file equals the NZB file size is delivered.
asio::awaitable<void> FetchAcceptsMultipartFileWithinNzbBound(Fixture& fixture)
{
	const std::string payload = MakePayload();
	fixture.Serve({{1, {WholeFileMultipartArticle("<m6>", payload, 7941607)}}});

	ConnectionSlot slot(4);
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}

	MemorySink sink;
	const ArticleExpectation expect{static_cast<int64_t>(payload.size()), {}, 7941607};
	const ArticleRequest requests[] = {{"<m6>", 0, expect}};
	std::array<ArticleReport, 1> reports{};
	const FetchResult result =
		co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, requests, {}, reports);

	BOOST_CHECK(result.error == Error::None);
	BOOST_CHECK(reports[0].outcome == ArticleOutcome::Ok);
	BOOST_CHECK_EQUAL(sink.begins, 1u);
}

/// A header size exactly NZB_SIZE_ALLOWANCE above the NZB bytes attribute is still delivered.
asio::awaitable<void> FetchAcceptsHeaderWithinNzbAllowance(Fixture& fixture)
{
	const std::string payload(100 + static_cast<size_t>(NZB_SIZE_ALLOWANCE), 'x');
	fixture.Serve({{1, {ArticleReply("<b1>", payload, Crc32Of(payload))}}});

	ConnectionSlot slot(2);
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}

	MemorySink sink;
	const ArticleRequest requests[] = {{"<b1>", 0, {100, {}, 0}}};
	std::array<ArticleReport, 1> reports{};
	const FetchResult result =
		co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, requests, {}, reports);

	BOOST_CHECK_EQUAL(result.failed, 0u);
	BOOST_CHECK(reports[0].outcome == ArticleOutcome::Ok);
	BOOST_CHECK_EQUAL(sink.begins, 1u);
}

/// A header size one byte past the NZB bytes attribute plus NZB_SIZE_ALLOWANCE is another article: rejected before the
/// sink.
asio::awaitable<void> FetchRejectsHeaderAboveNzbAllowance(Fixture& fixture)
{
	const std::string payload(100 + static_cast<size_t>(NZB_SIZE_ALLOWANCE) + 1, 'x');
	fixture.Serve({{1, {ArticleReply("<b2>", payload, Crc32Of(payload))}}});

	ConnectionSlot slot(2);
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}

	MemorySink sink;
	const ArticleRequest requests[] = {{"<b2>", 0, {100, {}, 0}}};
	std::array<ArticleReport, 1> reports{};
	const FetchResult result =
		co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, requests, {}, reports);

	BOOST_CHECK(result.error == Error::None);
	BOOST_CHECK_EQUAL(result.failed, 1u);
	BOOST_CHECK(reports[0].outcome == ArticleOutcome::Failed);
	BOOST_CHECK(reports[0].error == Error::ArticleMismatch);
	BOOST_CHECK_EQUAL(sink.begins, 0u);
}

/// A yEnc body smaller than the NZB bytes attribute is accepted: real posts carry inaccurate bytes values.
asio::awaitable<void> FetchAcceptsDecodedBelowNzbBytes(Fixture& fixture)
{
	const std::string payload = MakePayload().substr(0, 181);
	const uint32_t crc = Crc32Of(payload);
	fixture.Serve({{1, {ArticleReply("<s1>", payload, crc)}}});

	ConnectionSlot slot(2);
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}

	const auto size = static_cast<int64_t>(payload.size());
	MemorySink sink;
	const ArticleRequest requests[] = {{"<s1>", 0, {372, {}, 0}}};
	const FetchResult result = co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, requests);
	BOOST_CHECK_EQUAL(result.completed, 1u);
	BOOST_CHECK_EQUAL(result.failed, 0u);
	BOOST_CHECK_EQUAL(sink.begins, 1u);
	BOOST_REQUIRE_EQUAL(sink.articles.size(), 1u);
	BOOST_CHECK_EQUAL(sink.articles[0], payload);
}

/// UU declares no size, so the NZB bytes bound the decoded body. Decoded data is smaller than the encoded text.
asio::awaitable<void> FetchUuWithinNzbBytes(Fixture& fixture)
{
	const std::string payload = MakePayload();
	const std::string article = uu_fixtures::EncodeUuArticle("file.bin", payload);
	fixture.Serve({{1, {"222 0 <u1>\r\n" + article}}});

	ConnectionSlot slot(4);
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}

	MemorySink sink;
	const ArticleExpectation expect{static_cast<int64_t>(article.size()), {}, 0};
	const ArticleRequest requests[] = {{"<u1>", 0, expect}};
	std::array<ArticleReport, 1> reports{};
	const FetchResult result =
		co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, requests, {}, reports);

	BOOST_CHECK(result.error == Error::None);
	BOOST_CHECK_EQUAL(result.completed, 1u);
	BOOST_CHECK(reports[0].outcome == ArticleOutcome::Ok);
	BOOST_CHECK_EQUAL(sink.ends, 1u);
	BOOST_CHECK(sink.articles.size() == 1 && sink.articles[0] == payload);
}

asio::awaitable<void> FetchUuBeyondNzbBytes(Fixture& fixture)
{
	const std::string payload = MakePayload();
	fixture.Serve({{1, {"222 0 <u2>\r\n" + uu_fixtures::EncodeUuArticle("file.bin", payload)}}});

	ConnectionSlot slot(4);
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}

	MemorySink sink;
	const ArticleExpectation expect{static_cast<int64_t>(payload.size()) - 1, {}, 0};
	const ArticleRequest requests[] = {{"<u2>", 0, expect}};
	std::array<ArticleReport, 1> reports{};
	const FetchResult result =
		co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, requests, {}, reports);

	BOOST_CHECK(result.error == Error::None);
	BOOST_CHECK_EQUAL(result.failed, 1u);
	BOOST_CHECK(reports[0].outcome == ArticleOutcome::Failed);
	BOOST_CHECK(reports[0].error == Error::ArticleMismatch);
	BOOST_CHECK_EQUAL(sink.ends, 0u);
}

/// The header declares half of the body. The excess must never reach the sink, and the
/// session survives because the body is still drained to its end.
asio::awaitable<void> FetchRejectsBodyLongerThanDeclared(Fixture& fixture)
{
	const std::string payload = MakePayload();
	const std::string article = "222 0 <l1>\r\n=ybegin line=128 size=" + std::to_string(payload.size() / 2) +
								" name=test.bin\r\n" + EncodeYenc(payload) +
								"=yend size=" + std::to_string(payload.size()) + " crc32=" + CrcHex(Crc32Of(payload)) +
								"\r\n.\r\n";
	fixture.Serve({{1, {article}}});

	ConnectionSlot slot(4);
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}

	MemorySink sink;
	const ArticleRequest requests[] = {{"<l1>", 0, {}}};
	std::array<ArticleReport, 1> reports{};
	const FetchResult result =
		co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, requests, {}, reports);

	BOOST_CHECK(result.error == Error::None);
	BOOST_CHECK_EQUAL(result.failed, 1u);
	BOOST_CHECK(reports[0].error == Error::ProtocolViolation);
	BOOST_CHECK_EQUAL(sink.ends, 0u);
	BOOST_CHECK_LE(sink.current.size(), payload.size() / 2);
}

/// With the CRC check off, a wrong CRC in the trailer must not reject the article.
asio::awaitable<void> FetchCrcMismatchAcceptedWithoutCheck(Fixture& fixture)
{
	const std::string payload = MakePayload();
	fixture.Serve({{1, {ArticleReply("<c1>", payload, Crc32Of(payload) ^ 1u)}}});

	ConnectionSlot slot(4);
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}

	MemorySink sink;
	const ArticleRequest requests[] = {{"<c1>", 0, {}}};
	std::array<ArticleReport, 1> reports{};
	FetchOptions options;
	options.crcCheck = false;
	const FetchResult result =
		co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, requests, options, reports);

	BOOST_CHECK(result.error == Error::None);
	BOOST_CHECK(reports[0].outcome == ArticleOutcome::Ok);
	BOOST_REQUIRE_EQUAL(sink.articles.size(), 1u);
	BOOST_CHECK_EQUAL(sink.articles[0], payload);
}

/// Every body byte the decoder consumes is reported once; the status line is not body.
asio::awaitable<void> FetchReportsBodyBytesConsumed(Fixture& fixture)
{
	const std::string payload = MakePayload();
	const std::string article = ArticleReply("<b1>", payload, Crc32Of(payload));
	fixture.Serve({{1, {article}}});

	ConnectionSlot slot(4);
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}

	size_t counted = 0;
	MemorySink sink;
	const ArticleRequest requests[] = {{"<b1>", 0, {}}};
	std::array<ArticleReport, 1> reports{};
	FetchOptions options;
	options.onBodyBytes = [&counted](size_t bytes) { counted += bytes; };
	const FetchResult result =
		co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, requests, options, reports);

	const size_t statusLineSize = article.find('\n') + 1;
	BOOST_CHECK(result.error == Error::None);
	BOOST_CHECK_EQUAL(counted, article.size() - statusLineSize);
}

/// Records the size of each Write, to see how the fetcher batches decoded bytes.
class WriteSizeSink final : public ArticleSink
{
public:
	Awaitable<Result<void>> Begin(const ArticleMeta&, int64_t) override { co_return Result<void>{}; }

	Awaitable<Result<void>> Write(std::span<const char> data) override
	{
		writeSizes.push_back(data.size());
		current.append(data.data(), data.size());
		co_return Result<void>{};
	}

	Awaitable<Result<void>> End(const ArticleMeta&) override { co_return Result<void>{}; }
	Awaitable<void> Close(bool) override { co_return; }

	std::vector<size_t> writeSizes;
	std::string current;
};

/// Decoded bytes reach the sink in batches of at least 240 KB (buffer minus one TLS record); only the final write may be smaller.
asio::awaitable<void> FetchBatchesSinkWrites(Fixture& fixture)
{
	std::string line(98, 'x');
	line += "\r\n";
	std::string body;
	for (int i = 0; i < 10000; ++i)
	{
		body += line;
	}
	// A short first read would reach the sink as a short write unless the fetcher batches it.
	const std::string head = "220 0 <r1>\r\n" + body.substr(0, 100000);
	fixture.ServePaused(head, body.substr(100000) + ".\r\n", 100ms);

	ConnectionSlot slot(4);
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}

	WriteSizeSink sink;
	const ArticleRequest requests[] = {{"<r1>", 0, {}}};
	std::array<ArticleReport, 1> reports{};
	FetchOptions options;
	options.rawMode = true;
	const FetchResult result =
		co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, requests, options, reports);

	BOOST_CHECK(result.error == Error::None);
	BOOST_CHECK(reports[0].outcome == ArticleOutcome::Ok);
	BOOST_CHECK(sink.current == body);
	BOOST_REQUIRE(!sink.writeSizes.empty());
	for (size_t index = 0; index + 1 < sink.writeSizes.size(); ++index)
	{
		BOOST_CHECK_GE(sink.writeSizes[index], size_t{240} * 1024);
	}
}

/// Raw mode asks for ARTICLE, keeps the headers, unstuffs dots and drops the terminator.
asio::awaitable<void> FetchRawArticleKeepsHeaders(Fixture& fixture)
{
	fixture.Serve({{1, {"220 0 <r1>\r\nSubject: x\r\n\r\nline one\r\n..dotted\r\n.\r\n"}}});

	ConnectionSlot slot(4);
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}

	MemorySink sink;
	const ArticleRequest requests[] = {{"<r1>", 0, {}}};
	std::array<ArticleReport, 1> reports{};
	FetchOptions options;
	options.rawMode = true;
	const FetchResult result =
		co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, requests, options, reports);

	BOOST_CHECK(result.error == Error::None);
	BOOST_CHECK(reports[0].outcome == ArticleOutcome::Ok);
	BOOST_REQUIRE_EQUAL(fixture.trace->lines.size(), 1u);
	BOOST_CHECK_EQUAL(fixture.trace->lines[0], "ARTICLE <r1>");
	BOOST_REQUIRE_EQUAL(sink.articles.size(), 1u);
	BOOST_CHECK_EQUAL(sink.articles[0], "Subject: x\r\n\r\nline one\r\n.dotted\r\n");
}

/// =ybegin size= may carry the part size on multipart posts; =ypart and the accepted file
/// size must decide, so this article is accepted.
asio::awaitable<void> FetchAcceptsMultipartWithPartSize(Fixture& fixture)
{
	const std::string payload = MakePayload();
	fixture.Serve({{1, {PartArticle("<m2>", payload, 1001)}}});

	ConnectionSlot slot(4);
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}

	MemorySink sink;
	WrittenRanges written;
	written.Add(0, 1000);
	const ArticleExpectation expect{static_cast<int64_t>(payload.size()), &written, 100000};
	const ArticleRequest requests[] = {{"<m2>", 1000, expect}};
	std::array<ArticleReport, 1> reports{};
	const FetchResult result =
		co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, requests, {}, reports);

	BOOST_CHECK(result.error == Error::None);
	BOOST_CHECK_EQUAL(result.completed, 1u);
	BOOST_CHECK(reports[0].outcome == ArticleOutcome::Ok);
	BOOST_CHECK(reports[0].bytes == static_cast<int64_t>(payload.size()));
	BOOST_CHECK_EQUAL(sink.articles.size(), 1u);
	BOOST_CHECK(sink.articles[0] == payload);
}

/// A sink error mid-body is an article error: the session stays usable for the next article.
asio::awaitable<void> FetchSinkFailureMidBody(Fixture& fixture)
{
	const std::string payload = MakePayload();
	fixture.ServeSliding(
		{ArticleReply("<s1>", payload, Crc32Of(payload)), ArticleReply("<s2>", payload, Crc32Of(payload))});

	ConnectionSlot slot(4);
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}

	FailingSink sink;
	const ArticleRequest requests[] = {{"<s1>", 0}, {"<s2>", 0}};
	std::array<ArticleReport, 2> reports{};
	const FetchResult result =
		co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, requests, {}, reports);

	BOOST_CHECK(result.error == Error::None);
	BOOST_CHECK_EQUAL(result.failed, 1u);
	BOOST_CHECK_EQUAL(result.completed, 1u);
	BOOST_CHECK(reports[0].outcome == ArticleOutcome::Failed);
	BOOST_CHECK(reports[0].error == Error::LocalFailure);
	BOOST_CHECK(reports[1].outcome == ArticleOutcome::Ok);
	BOOST_CHECK_EQUAL(sink.ends, 1u);
}

/// An allocation failure inside the sink must not escape the coroutine; every request is requeued.
asio::awaitable<void> FetchSinkThrowsBadAlloc(Fixture& fixture)
{
	const std::string payload = MakePayload();
	fixture.Serve({{1, {ArticleReply("<t1>", payload, Crc32Of(payload))}}});

	ConnectionSlot slot;
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}

	ThrowingSink sink;
	const ArticleRequest requests[] = {{"<t1>", 0}, {"<t2>", 0}};
	std::array<ArticleReport, 2> reports{};
	const FetchResult result =
		co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, requests, {}, reports);

	BOOST_CHECK(result.error == Error::ResourceExhausted);
	BOOST_CHECK_EQUAL(result.completed, 0u);
	BOOST_CHECK_EQUAL(result.failed, 0u);
	BOOST_CHECK(reports[0].outcome == ArticleOutcome::Pending);
	BOOST_CHECK(reports[1].outcome == ArticleOutcome::Pending);
}

/// Cancel leaves no article to requeue: the sent ones and the ones not yet sent are all reported Canceled.
asio::awaitable<void> FetchAbortLeavesNothingToRequeue(Fixture& fixture)
{
	fixture.ServeSliding({});

	ConnectionSlot slot(2);
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}

	std::thread aborter{[&slot]
						{
							std::this_thread::sleep_for(200ms);
							slot.Client().Abort();
						}};

	MemorySink sink;
	const ArticleRequest requests[] = {{"<u1>", 0}, {"<u2>", 0}, {"<u3>", 0}};
	std::array<ArticleReport, 3> reports{};
	const FetchResult result =
		co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, requests, {}, reports);
	aborter.join();

	BOOST_CHECK(result.error == Error::Canceled);
	BOOST_CHECK(reports[0].outcome == ArticleOutcome::Canceled);
	BOOST_CHECK(reports[1].outcome == ArticleOutcome::Canceled);
	BOOST_CHECK(reports[2].outcome == ArticleOutcome::Canceled);
}

} // namespace

/// A batch with one sink per request: each article reaches the sink of its own request.
asio::awaitable<void> FetchEachArticleToItsOwnSink(Fixture& fixture)
{
	const std::string first = MakePayload();
	const std::string second = MakePayload() + "!";
	fixture.Serve({{2, {ArticleReply("<s1>", first, Crc32Of(first)), ArticleReply("<s2>", second, Crc32Of(second))}}});

	ConnectionSlot slot(4);
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}

	MemorySink firstSink;
	MemorySink secondSink;
	ArticleSink* const sinks[] = {&firstSink, &secondSink};
	const ArticleRequest requests[] = {{"<s1>", 0}, {"<s2>", 0}};
	ArticleReport reports[2];
	const FetchResult result =
		co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sinks, requests, {}, reports);

	BOOST_CHECK(result.error == Error::None);
	BOOST_CHECK_EQUAL(result.completed, 2u);
	BOOST_REQUIRE_EQUAL(firstSink.articles.size(), 1u);
	BOOST_CHECK_EQUAL(firstSink.articles[0], first);
	BOOST_REQUIRE_EQUAL(secondSink.articles.size(), 1u);
	BOOST_CHECK_EQUAL(secondSink.articles[0], second);
	BOOST_CHECK_EQUAL(firstSink.ends, 1u);
	BOOST_CHECK_EQUAL(secondSink.ends, 1u);
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_FetchesOneArticle)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchOneArticle(fixture));
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_EachArticleGoesToItsOwnSink)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchEachArticleToItsOwnSink(fixture));
}

/// The source has no more articles after the first one: nothing else is sent, and the one sent is read.
asio::awaitable<void> FetchStopsWhenSourceIsEmpty(Fixture& fixture)
{
	const std::string payload = MakePayload();
	fixture.Serve({{1, {ArticleReply("<h1>", payload, Crc32Of(payload))}}});

	ConnectionSlot slot;
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}

	MemorySink sink;
	const ArticleRequest requests[] = {{"<h1>", 0}};
	ArticleReport reports[1];
	const FetchResult result =
		co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, requests, {}, reports);

	BOOST_CHECK(result.error == Error::None);
	BOOST_CHECK_EQUAL(result.completed, 1u);
	BOOST_CHECK(reports[0].outcome == ArticleOutcome::Ok);
	const std::vector<std::string> expected = {"BODY <h1>"};
	BOOST_CHECK(fixture.trace->lines == expected);
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_FetchesWithWindowOne)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchWithWindowOne(fixture));
}

/// A reused session that the server dropped: its first command is lost before any reply byte, so it is idle-lost.
asio::awaitable<void> FetchDropOfReusedSession(Fixture& fixture, bool reused)
{
	fixture.ServeDropAfterRequest();

	ConnectionSlot slot;
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}

	MemorySink sink;
	const ArticleRequest requests[] = {{"<d1>", 0}, {"<d2>", 0}};
	ArticleReport reports[2];
	FetchOptions options;
	options.reusedSession = reused;
	const FetchResult result =
		co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, requests, options, reports);

	BOOST_CHECK(result.error == Error::ConnectionLost);
	BOOST_CHECK_EQUAL(result.idleLost, reused);
	BOOST_CHECK_EQUAL(sink.articles.size(), 0u);
}

/// A loss after an answer in the same batch is not idle: the session has answered, so the article is charged.
asio::awaitable<void> FetchLossAfterAnswerIsNotIdleLost(Fixture& fixture)
{
	fixture.ServeAnswerThenDrop("430 no such article\r\n");

	ConnectionSlot slot;
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}

	MemorySink sink;
	const ArticleRequest requests[] = {{"<e1>", 0}, {"<e2>", 0}};
	ArticleReport reports[2];
	FetchOptions options;
	options.reusedSession = true;
	const FetchResult result =
		co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, requests, options, reports);

	BOOST_CHECK(result.error == Error::ConnectionLost);
	BOOST_CHECK(!result.idleLost);
	BOOST_CHECK(reports[0].outcome == ArticleOutcome::NotFound);
	BOOST_CHECK(reports[1].outcome == ArticleOutcome::Pending);
}

/// A window of two: the source has two articles, so the window fills with both and nothing more is sent. Both are read.
asio::awaitable<void> FetchReadsSentRequestsWhenSourceRunsOut(Fixture& fixture)
{
	const std::string payload = MakePayload();
	const uint32_t crc = Crc32Of(payload);
	fixture.Serve({{2, {ArticleReply("<q1>", payload, crc), ArticleReply("<q2>", payload, crc)}}});

	ConnectionSlot slot(PipelineLimits{2, 4});
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}

	MemorySink sink;
	const ArticleRequest requests[] = {{"<q1>", 0}, {"<q2>", 0}};
	ArticleReport reports[2];
	const FetchResult result =
		co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, requests, {}, reports);

	BOOST_CHECK(result.error == Error::None);
	BOOST_CHECK_EQUAL(result.completed, 2u);
	BOOST_CHECK(reports[0].outcome == ArticleOutcome::Ok);
	BOOST_CHECK(reports[1].outcome == ArticleOutcome::Ok);
	const std::vector<std::string> expected = {"BODY <q1>", "BODY <q2>"};
	BOOST_CHECK(fixture.trace->lines == expected);
}

/// A source with no article sends nothing.
asio::awaitable<void> FetchEmptySourceSendsNothing(Fixture& fixture)
{
	ConnectionSlot slot;
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}

	MemorySink sink;
	FetchOptions options;
	const FetchResult result = co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink,
												   std::span<const ArticleRequest>{}, options, {});

	BOOST_CHECK(result.error == Error::None);
	BOOST_CHECK_EQUAL(result.completed, 0u);
	BOOST_CHECK(fixture.trace->lines.empty());
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_NoRequestSentAfterSourceEnds)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchStopsWhenSourceIsEmpty(fixture));
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_WindowSentAndReadWhenSourceRunsOut)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchReadsSentRequestsWhenSourceRunsOut(fixture));
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_ReusedSessionDroppedBeforeReplyIsIdleLost)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchDropOfReusedSession(fixture, true));
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_LossAfterAnswerIsNotIdleLost)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchLossAfterAnswerIsNotIdleLost(fixture));
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_NewSessionDroppedBeforeReplyIsNotIdleLost)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchDropOfReusedSession(fixture, false));
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_EmptySourceSendsNothing)
{
	Fixture fixture;
	fixture.Serve({});
	RunBlocking(fixture.ctx, FetchEmptySourceSendsNothing(fixture));
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_ReopenFailureKeepsSession)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, ReopenFailureKeepsSession(fixture));
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_KeepsWindowFull)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchSlidingWindow(fixture));
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_RefillAfterEveryReply)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchRefillAfterEveryReply(fixture));
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_NotFoundMidWindow)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchNotFoundMidWindow(fixture));
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_CrcMismatchKeepsSession)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchCrcMismatchKeepsSession(fixture));
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_RejectedPipeliningKeepsSession)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchRejectedPipeliningKeepsSession(fixture));
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_AcceptsUnknownExpectations)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchAcceptsUnknownExpectations(fixture));
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_ReportsOutcomePerArticle)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchReportsOutcomePerArticle(fixture));
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_LeavesPendingAfterSessionError)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchLeavesPendingAfterSessionError(fixture));
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_RejectsBodyLongerThanDeclared)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchRejectsBodyLongerThanDeclared(fixture));
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_CrcMismatchAcceptedWithoutCheck)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchCrcMismatchAcceptedWithoutCheck(fixture));
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_ReportsBodyBytesConsumed)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchReportsBodyBytesConsumed(fixture));
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_RawArticleKeepsHeaders)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchRawArticleKeepsHeaders(fixture));
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_BatchesSinkWrites)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchBatchesSinkWrites(fixture));
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_RejectsOverlappingCommittedRange)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchRejectsOverlappingCommittedRange(fixture));
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_RejectsFileLargerThanNzbBound)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchRejectsFileLargerThanNzbBound(fixture));
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_RejectsMultipartFileLargerThanNzbBound)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchRejectsMultipartFileLargerThanNzbBound(fixture, 52428800));
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_RejectsMultipartFileOneByteAboveNzbBound)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchRejectsMultipartFileLargerThanNzbBound(fixture, 7941608));
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_AcceptsMultipartFileWithinNzbBound)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchAcceptsMultipartFileWithinNzbBound(fixture));
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_AcceptsHeaderWithinNzbAllowance)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchAcceptsHeaderWithinNzbAllowance(fixture));
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_RejectsHeaderAboveNzbAllowance)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchRejectsHeaderAboveNzbAllowance(fixture));
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_AcceptsDecodedBelowNzbBytes)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchAcceptsDecodedBelowNzbBytes(fixture));
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_UuWithinNzbBytesIsDelivered)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchUuWithinNzbBytes(fixture));
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_UuBeyondNzbBytesIsRejected)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchUuBeyondNzbBytes(fixture));
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_AcceptsMultipartWithPartSize)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchAcceptsMultipartWithPartSize(fixture));
}

/// =ybegin without size= leaves the file size unknown; the NZB bound must still contain the =ypart range.
asio::awaitable<void> FetchRejectsRangedPartBeyondNzbBoundWithoutFileSize(Fixture& fixture)
{
	const std::string payload = MakePayload();
	const std::string article =
		"222 0 <m3>\r\n=ybegin part=2 total=2 line=128 name=test.bin\r\n=ypart begin=5000000001 end=" +
		std::to_string(5000000000 + static_cast<int64_t>(payload.size())) + "\r\n" + EncodeYenc(payload) +
		"=yend size=" + std::to_string(payload.size()) + " part=2 pcrc32=" + CrcHex(Crc32Of(payload)) + "\r\n.\r\n";
	fixture.Serve({{1, {article}}});

	ConnectionSlot slot(4);
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}

	MemorySink sink;
	const ArticleExpectation expect{static_cast<int64_t>(payload.size()), {}, 100000};
	const ArticleRequest requests[] = {{"<m3>", 0, expect}};
	std::array<ArticleReport, 1> reports{};
	const FetchResult result =
		co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, requests, {}, reports);

	BOOST_CHECK(result.error == Error::None);
	BOOST_CHECK_EQUAL(result.failed, 1u);
	BOOST_CHECK(reports[0].error == Error::ArticleMismatch);
	BOOST_CHECK_EQUAL(sink.begins, 0u);
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_RejectsRangedPartBeyondNzbBoundWithoutFileSize)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchRejectsRangedPartBeyondNzbBoundWithoutFileSize(fixture));
}

/// On a multipart article =ybegin size= may be the part size; without a known file size the =ypart range must be
/// accepted.
asio::awaitable<void> FetchAcceptsMultipartWhosePartSizeIsDeclared(Fixture& fixture)
{
	const std::string payload = MakePayload();
	fixture.Serve({{1, {PartArticle("<m4>", payload, 1001)}}});

	ConnectionSlot slot(4);
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}

	MemorySink sink;
	const ArticleExpectation expect{static_cast<int64_t>(payload.size()), {}, 0};
	const ArticleRequest requests[] = {{"<m4>", 1000, expect}};
	std::array<ArticleReport, 1> reports{};
	const FetchResult result =
		co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, requests, {}, reports);

	BOOST_CHECK(result.error == Error::None);
	BOOST_CHECK(reports[0].outcome == ArticleOutcome::Ok);
	BOOST_REQUIRE_EQUAL(sink.articles.size(), 1u);
	BOOST_CHECK(sink.articles[0] == payload);
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_AcceptsMultipartWhosePartSizeIsDeclared)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchAcceptsMultipartWhosePartSizeIsDeclared(fixture));
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_SinkFailureMidBody)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchSinkFailureMidBody(fixture));
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_SinkThrowsBadAlloc)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchSinkThrowsBadAlloc(fixture));
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_AbortLeavesNothingToRequeue)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchAbortLeavesNothingToRequeue(fixture));
}

/// The server answers the first article, then stalls. The article deadline (300 ms)
/// must fire long before the 2 s read timeout, and the session must be reported as Timeout.
asio::awaitable<void> FetchHitsArticleDeadline(Fixture& fixture)
{
	const std::string payload = MakePayload();
	fixture.ServeSliding({ArticleReply("<d1>", payload, Crc32Of(payload), true)});

	ConnectionSlot slot(4);
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}

	MemorySink sink;
	const ArticleRequest requests[] = {{"<d1>", 0}, {"<d2>", 0}};
	FetchOptions options;
	options.articleDeadline = 300ms;
	ArticleReport reports[2];
	const auto started = std::chrono::steady_clock::now();
	const FetchResult result =
		co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, requests, options, reports);
	const auto elapsed = std::chrono::steady_clock::now() - started;

	BOOST_CHECK(result.error == Error::Timeout);
	BOOST_CHECK_EQUAL(result.completed, 1u);
	BOOST_CHECK(reports[0].outcome == ArticleOutcome::Ok);
	BOOST_CHECK(reports[1].outcome == ArticleOutcome::Pending);
	BOOST_CHECK_LT(elapsed, 1500ms);
}

/// The second request gets no status line. The status budget (300 ms) must end that wait long before the article
/// deadline (10 s) or the 2 s read timeout.
asio::awaitable<void> FetchSilentStatusLineHitsStatusBudget(Fixture& fixture)
{
	const std::string payload = MakePayload();
	fixture.ServeSliding({ArticleReply("<t1>", payload, Crc32Of(payload), true)});

	ConnectionSlot slot(4);
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}

	MemorySink sink;
	const ArticleRequest requests[] = {{"<t1>", 0}, {"<t2>", 0}};
	FetchOptions options;
	options.articleDeadline = 10s;
	options.statusBudget = [] { return std::optional<std::chrono::milliseconds>(300ms); };
	// A silent wait is not a sample: only the first article's status line reports.
	size_t reported = 0;
	options.onStatusWait = [&reported](std::chrono::milliseconds) { ++reported; };
	ArticleReport reports[2];
	const auto started = std::chrono::steady_clock::now();
	const FetchResult result =
		co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, requests, options, reports);
	const auto elapsed = std::chrono::steady_clock::now() - started;

	BOOST_CHECK(result.error == Error::Timeout);
	BOOST_CHECK(reports[0].outcome == ArticleOutcome::Ok);
	BOOST_CHECK(reports[1].outcome == ArticleOutcome::Pending);
	BOOST_CHECK_EQUAL(reported, 1u);
	BOOST_CHECK_LT(elapsed, 1500ms);
}

/// The status line arrives at once and the body pauses for 600 ms, longer than the 300 ms status budget and shorter
/// than the article deadline (10 s). The body must still be delivered: its limit starts at the status line.
asio::awaitable<void> FetchStatusBudgetDoesNotBoundBody(Fixture& fixture)
{
	const std::string payload = MakePayload();
	const std::string reply = ArticleReply("<b1>", payload, Crc32Of(payload));
	const size_t split = reply.find("\r\n") + 2; // the status line goes out first
	fixture.ServePaused(reply.substr(0, split), reply.substr(split), 600ms);

	ConnectionSlot slot(4);
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}

	MemorySink sink;
	const ArticleRequest requests[] = {{"<b1>", 0}};
	FetchOptions options;
	options.articleDeadline = 10s;
	options.statusBudget = [] { return std::optional<std::chrono::milliseconds>(300ms); };
	ArticleReport reports[1];
	const FetchResult result =
		co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, requests, options, reports);

	BOOST_CHECK(result.error == Error::None);
	BOOST_CHECK(reports[0].outcome == ArticleOutcome::Ok);
	BOOST_CHECK_EQUAL(sink.articles.size(), 1u);
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_SilentStatusLineHitsStatusBudget)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchSilentStatusLineHitsStatusBudget(fixture));
}

/// A measured status budget (10 s) is set; the silent status line must end inside [lowerBound, upperBound). With no
/// expected error the code is not checked: the fixture server closes its socket 2 s in (HoldOpen), the same instant as
/// the 2 s read timeout, so the wait may end as Timeout or ConnectionLost.
asio::awaitable<void> FetchStatusBudgetWindow(Fixture& fixture, std::chrono::milliseconds article,
											  std::chrono::milliseconds status, std::chrono::milliseconds lowerBound,
											  std::chrono::milliseconds upperBound, std::optional<Error> expected)
{
	const std::string payload = MakePayload();
	fixture.ServeSliding({ArticleReply("<c1>", payload, Crc32Of(payload), true)});

	ConnectionSlot slot(4);
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}

	MemorySink sink;
	const ArticleRequest requests[] = {{"<c1>", 0}, {"<c2>", 0}};
	FetchOptions options;
	options.articleDeadline = article;
	options.statusBudget = [status] { return std::optional<std::chrono::milliseconds>(status); };
	ArticleReport reports[2];
	const auto started = std::chrono::steady_clock::now();
	const FetchResult result =
		co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, requests, options, reports);
	const auto elapsed = std::chrono::steady_clock::now() - started;

	if (expected)
	{
		BOOST_CHECK(result.error == *expected);
	}
	BOOST_CHECK(reports[0].outcome == ArticleOutcome::Ok);
	BOOST_CHECK_GE(elapsed, lowerBound);
	BOOST_CHECK_LT(elapsed, upperBound);
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_StatusBudgetIsClampedToArticleDeadline)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchStatusBudgetWindow(fixture, 300ms, 10s, 250ms, 1500ms, Error::Timeout));
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_StatusBudgetDoesNotBoundBody)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchStatusBudgetDoesNotBoundBody(fixture));
}

/// Every status line reports its wait as it arrives: at the second status line the first article is already in the
/// sink, which a callback at the end of the batch would not show.
asio::awaitable<void> FetchReportsEachStatusWait(Fixture& fixture)
{
	const std::string payload = MakePayload();
	const uint32_t crc = Crc32Of(payload);
	fixture.Serve({{2, {ArticleReply("<w1>", payload, crc), ArticleReply("<w2>", payload, crc)}}});

	ConnectionSlot slot(4);
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}

	MemorySink sink;
	const ArticleRequest requests[] = {{"<w1>", 0}, {"<w2>", 0}};
	std::vector<size_t> storedAtWait;
	FetchOptions options;
	options.onStatusWait = [&](std::chrono::milliseconds) { storedAtWait.push_back(sink.articles.size()); };
	const FetchResult result =
		co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, requests, options);

	BOOST_CHECK(result.error == Error::None);
	const std::vector<size_t> expected = {0, 1};
	BOOST_CHECK(storedAtWait == expected);
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_ReportsEachStatusWait)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchReportsEachStatusWait(fixture));
}

/// Abort() from another thread must end a stalled batch with an error, without waiting for the read timeout.
asio::awaitable<void> FetchAbortedFromAnotherThread(Fixture& fixture)
{
	fixture.ServeSliding({});

	ConnectionSlot slot(4);
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}

	std::thread aborter{[&slot]
						{
							std::this_thread::sleep_for(200ms);
							slot.Client().Abort();
						}};

	MemorySink sink;
	const ArticleRequest requests[] = {{"<c1>", 0}};
	std::array<ArticleReport, 1> reports{};
	const auto started = std::chrono::steady_clock::now();
	const FetchResult result =
		co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, requests, {}, reports);
	const auto elapsed = std::chrono::steady_clock::now() - started;
	aborter.join();

	BOOST_CHECK(result.error == Error::Canceled);
	BOOST_CHECK_EQUAL(result.completed, 0u);
	BOOST_CHECK(reports[0].outcome == ArticleOutcome::Canceled);
	BOOST_CHECK_LT(elapsed, 1500ms);
}

/// The group is joined once per session; a repeated EnsureGroup for the same group sends nothing.
asio::awaitable<void> SlotJoinsGroupOnce(Fixture& fixture)
{
	const std::string payload = MakePayload();
	fixture.Serve({
		{1, {"211 1 1 1 alt.test\r\n"}},
		{1, {ArticleReply("<g1>", payload, Crc32Of(payload))}},
	});

	ConnectionSlot slot;
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}
	for (int i = 0; i < 2; ++i)
	{
		if (const auto joined = co_await slot.EnsureGroup("alt.test"); joined.has_error())
		{
			BOOST_FAIL("group join failed");
			co_return;
		}
	}

	MemorySink sink;
	const ArticleRequest requests[] = {{"<g1>", 0}};
	const FetchResult result = co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, requests);
	BOOST_CHECK(result.error == Error::None);
	BOOST_CHECK_EQUAL(result.completed, 1u);
	const std::vector<std::string> expected = {"GROUP alt.test", "BODY <g1>"};
	BOOST_CHECK(fixture.trace->lines == expected);
}

/// 411 is a per-file answer: the session stays usable for the next article.
asio::awaitable<void> SlotKeepsSessionOnNoSuchGroup(Fixture& fixture)
{
	const std::string payload = MakePayload();
	fixture.Serve({
		{1, {"411 no such group\r\n"}},
		{1, {ArticleReply("<m1>", payload, Crc32Of(payload))}},
	});

	ConnectionSlot slot;
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}
	NntpClient* const client = &slot.Client();

	const auto joined = co_await slot.EnsureGroup("alt.missing");
	BOOST_REQUIRE(joined.has_error());
	BOOST_CHECK(joined.error() == Error::NntpNoSuchGroup);
	BOOST_CHECK(slot.IsOpen());
	BOOST_CHECK_EQUAL(&slot.Client(), client);

	MemorySink sink;
	const ArticleRequest requests[] = {{"<m1>", 0}};
	const FetchResult result = co_await FetchBatch(slot.Client(), slot.Decoder(), slot.Pipeline(), sink, requests);
	BOOST_CHECK(result.error == Error::None);
	BOOST_CHECK_EQUAL(result.completed, 1u);
}

/// After Discard the next session starts without a selected group, so GROUP is sent again.
asio::awaitable<void> SlotRejoinsGroupAfterDiscard(Fixture& fixture)
{
	fixture.Serve({{1, {"211 1 1 1 alt.test\r\n"}}});
	fixture.Serve({{1, {"211 1 1 1 alt.test\r\n"}}});

	ConnectionSlot slot;
	if (const auto opened = co_await OpenSlot(slot, fixture.Endpoint()); !opened.Ok())
	{
		BOOST_FAIL("slot open failed");
		co_return;
	}
	co_await slot.EnsureGroup("alt.test");
	slot.Discard();
	BOOST_CHECK(!slot.IsOpen());

	if (const auto reopened = co_await OpenSlot(slot, fixture.Endpoint()); !reopened.Ok())
	{
		BOOST_FAIL("slot reopen failed");
		co_return;
	}
	co_await slot.EnsureGroup("alt.test");

	const std::vector<std::string> expected = {"GROUP alt.test", "GROUP alt.test"};
	BOOST_CHECK(fixture.trace->lines == expected);
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_HitsArticleDeadline)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchHitsArticleDeadline(fixture));
}

BOOST_AUTO_TEST_CASE(ArticleFetcher_AbortedFromAnotherThread)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, FetchAbortedFromAnotherThread(fixture));
}

BOOST_AUTO_TEST_CASE(ConnectionSlot_JoinsGroupOnce)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, SlotJoinsGroupOnce(fixture));
}

BOOST_AUTO_TEST_CASE(ConnectionSlot_KeepsSessionOnNoSuchGroup)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, SlotKeepsSessionOnNoSuchGroup(fixture));
}

BOOST_AUTO_TEST_CASE(ConnectionSlot_RejoinsGroupAfterDiscard)
{
	Fixture fixture;
	RunBlocking(fixture.ctx, SlotRejoinsGroupAfterDiscard(fixture));
}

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

BOOST_AUTO_TEST_SUITE_END()
