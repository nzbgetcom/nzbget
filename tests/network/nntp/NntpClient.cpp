#include "nzbget.h"

#include <boost/test/unit_test.hpp>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_future.hpp>

#include <algorithm>
#include <array>
#include <cstring>
#include <thread>

#include "ArticleDecoder.h"
#include "NntpClient.h"
#include "daemon/network/Connection.h"

using namespace network;
using namespace network::nntp;
using namespace std::chrono_literals;

BOOST_AUTO_TEST_SUITE(NntpClientSuite)

namespace
{

template <typename Awaitable> auto RunBlocking(asio::io_context& ctx, Awaitable&& awaitable)
{
	ctx.restart();
	auto fut = asio::co_spawn(ctx, std::forward<Awaitable>(awaitable), asio::use_future);
	std::thread stopper{[&ctx, &fut]
						{
							fut.wait();
							ctx.stop();
						}};
	ctx.run();
	stopper.join();
	return fut.get();
}

Options TestOptions()
{
	Options options;
	options.connectTimeout = 5s;
	options.readTimeout = 2s;
	options.writeTimeout = 2s;
	return options;
}

/** Scripted server: sends @c greeting, then answers each request line with the next reply. */
struct Script
{
	std::string greeting = "200 nzbget test ready\r\n";
	std::vector<std::string> replies;
	/** Keeps the connection open after the last reply, so the client waits instead of seeing EOF. */
	bool hold = false;
};

asio::awaitable<void> ServeOnce(tcp::acceptor& acceptor, Script script)
{
	auto [acceptError, socket] = co_await acceptor.async_accept(asio::as_tuple(asio::use_awaitable));
	if (acceptError)
	{
		co_return;
	}

	auto [greetError, greetSent] =
		co_await asio::async_write(socket, asio::buffer(script.greeting), asio::as_tuple(asio::use_awaitable));
	if (greetError)
	{
		co_return;
	}

	asio::streambuf requests;
	for (const std::string& reply : script.replies)
	{
		auto [readError, readSize] =
			co_await asio::async_read_until(socket, requests, '\n', asio::as_tuple(asio::use_awaitable));
		if (readError)
		{
			co_return;
		}
		// Consume the line: a buffered request would answer the next reply early and
		// leave a real request unread when the socket closes, which turns into an RST.
		requests.consume(readSize);
		auto [writeError, written] =
			co_await asio::async_write(socket, asio::buffer(reply), asio::as_tuple(asio::use_awaitable));
		if (writeError)
		{
			co_return;
		}
	}

	if (script.hold)
	{
		asio::steady_timer timer(socket.get_executor(), 30s);
		co_await timer.async_wait(asio::as_tuple(asio::use_awaitable));
	}
}

struct Fixture
{
	asio::io_context ctx;
	tcp::acceptor acceptor{ctx, tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0)};

	tcp::endpoint Endpoint() { return acceptor.local_endpoint(); }

	void Serve(Script script) { asio::co_spawn(ctx, ServeOnce(acceptor, std::move(script)), asio::detached); }
};

Awaitable<Result<std::shared_ptr<NntpClient>>> OpenGreeted(asio::io_context& ctx, tcp::endpoint endpoint)
{
	auto connection = std::make_shared<Connection>(ctx.get_executor(), TestOptions(), nullptr);
	if (auto r = co_await connection->Connect(endpoint); r.has_error())
	{
		co_return r.error();
	}
	auto client = std::make_shared<NntpClient>(connection);
	auto greeting = co_await client->ReadReply();
	if (greeting.has_error())
	{
		co_return greeting.error();
	}
	if (greeting.value().code != 200 && greeting.value().code != 201)
	{
		co_return Error::NntpUnexpectedResponse;
	}
	co_return client;
}

/// Sends DATE and reports only whether the exchange itself succeeded.
Awaitable<Result<void>> Probe(NntpClient& client)
{
	auto reply = co_await client.Command("DATE", {});
	if (reply.has_error())
	{
		co_return reply.error();
	}
	co_return Result<void>{};
}

/// The loop the article driver runs, in raw mode: the decoder frames the body and ends it.
Awaitable<Result<std::string>> ReadBody(NntpClient& client)
{
	ArticleDecoder decoder;
	decoder.Create(ArticleFormat::Raw, false);
	std::string body;
	for (;;)
	{
		const std::span<char> pending = client.Buffer().Pending();
		if (pending.empty())
		{
			if (auto r = co_await client.Fill(); r.has_error())
			{
				co_return r.error();
			}
			continue;
		}
		const DecodeStep step = decoder.Decode(pending, pending);
		body.append(pending.data(), step.produced);
		client.Buffer().Consume(step.consumed);
		if (step.complete)
		{
			client.FinishBody();
			co_return body;
		}
		if (step.consumed == 0 && step.produced == 0)
		{
			if (auto r = co_await client.Fill(); r.has_error())
			{
				co_return r.error();
			}
		}
	}
}

} // namespace

BOOST_AUTO_TEST_CASE(NntpClient_ConnectAcceptsGreeting)
{
	Fixture f;
	f.Serve({});
	auto result = RunBlocking(f.ctx,
							  [&f]() -> Awaitable<Result<void>>
							  {
								  auto client = co_await OpenGreeted(f.ctx, f.Endpoint());
								  if (client.has_error()) co_return client.error();
								  co_return Result<void>{};
							  }());
	BOOST_CHECK(!result.has_error());
}

BOOST_AUTO_TEST_CASE(NntpClient_CommandAndJoinGroup)
{
	Fixture f;
	f.Serve({.replies = {"111 20261126000000\r\n", "411 no such group\r\n", "211 1 1 1 alt.test\r\n"}});
	Error missingGroup = Error::None;
	int dateCode = 0;
	auto result = RunBlocking(f.ctx,
							  [&]() -> Awaitable<Result<void>>
							  {
								  auto opened = co_await OpenGreeted(f.ctx, f.Endpoint());
								  if (opened.has_error()) co_return opened.error();
								  NntpClient& client = *opened.value();
								  if (auto date = co_await client.Command("DATE", {}); date.has_error())
								  {
									  co_return date.error();
								  }
								  else
								  {
									  dateCode = date.value().code;
								  }
								  if (auto r = co_await client.JoinGroup("alt.missing"); r.has_error())
									  missingGroup = r.error();
								  co_return co_await client.JoinGroup("alt.test");
							  }());
	BOOST_CHECK_EQUAL(dateCode, 111);
	BOOST_CHECK(missingGroup == Error::NntpNoSuchGroup);
	BOOST_CHECK(!result.has_error());
}

BOOST_AUTO_TEST_CASE(NntpClient_PipelinedBodiesReadInOrder)
{
	Fixture f;
	f.Serve({.replies = {"222 0 <a@x> body\r\nline one\r\n..two\r\n.\r\n", "430 no such article\r\n",
						 "222 0 <c@x> body\r\nthird\r\n.\r\n"}});
	std::string bodyA;
	std::string bodyC;
	Error missing = Error::None;
	auto result = RunBlocking(f.ctx,
							  [&]() -> Awaitable<Result<void>>
							  {
								  auto opened = co_await OpenGreeted(f.ctx, f.Endpoint());
								  if (opened.has_error()) co_return opened.error();
								  NntpClient& client = *opened.value();
								  const std::array<std::string_view, 3> ids{"<a@x>", "<b@x>", "<c@x>"};
								  if (auto r = co_await client.SendBodyBatch(ids); r.has_error()) co_return r.error();

								  if (auto r = co_await client.ReadBodyStatus("<a@x>"); r.has_error())
									  co_return r.error();
								  auto a = co_await ReadBody(client);
								  if (a.has_error()) co_return a.error();
								  bodyA = a.value();

								  if (auto r = co_await client.ReadBodyStatus("<b@x>"); r.has_error())
									  missing = r.error();

								  if (auto r = co_await client.ReadBodyStatus("<c@x>"); r.has_error())
									  co_return r.error();
								  auto c = co_await ReadBody(client);
								  if (c.has_error()) co_return c.error();
								  bodyC = c.value();
								  co_return Result<void>{};
							  }());
	BOOST_CHECK(!result.has_error());
	BOOST_CHECK(missing == Error::NntpArticleNotFound);
	BOOST_CHECK_EQUAL(bodyA, "line one\r\n.two\r\n"); // dot-unstuffed per RFC 3977
	BOOST_CHECK_EQUAL(bodyC, "third\r\n");
}

BOOST_AUTO_TEST_CASE(NntpClient_SendBodyWhileBodyOpenIsRejected)
{
	Fixture f;
	f.Serve({.replies = {"222 0 <a@x>\r\nbody\r\n.\r\n"}});
	Error sendWhileOpen = Error::None;
	auto result = RunBlocking(f.ctx,
							  [&]() -> Awaitable<Result<void>>
							  {
								  auto opened = co_await OpenGreeted(f.ctx, f.Endpoint());
								  if (opened.has_error()) co_return opened.error();
								  NntpClient& client = *opened.value();
								  const std::array<std::string_view, 1> ids{"<a@x>"};
								  if (auto r = co_await client.SendBodyBatch(ids); r.has_error()) co_return r.error();
								  if (auto r = co_await client.ReadBodyStatus("<a@x>"); r.has_error())
									  co_return r.error();
								  if (auto r = co_await client.SendBodyBatch(ids); r.has_error())
									  sendWhileOpen = r.error();
								  co_return Result<void>{};
							  }());
	BOOST_CHECK(!result.has_error());
	BOOST_CHECK(sendWhileOpen == Error::InvalidState);
}

BOOST_AUTO_TEST_CASE(NntpClient_UnexpectedCodeIsReported)
{
	Fixture f;
	f.Serve({.replies = {"500 unknown command\r\n"}});
	auto result = RunBlocking(f.ctx,
							  [&f]() -> Awaitable<Result<void>>
							  {
								  auto opened = co_await OpenGreeted(f.ctx, f.Endpoint());
								  if (opened.has_error()) co_return opened.error();
								  co_return co_await opened.value()->JoinGroup("alt.test");
							  }());
	BOOST_CHECK(result.has_error() && result.error() == Error::NntpUnknownCommand);
}

BOOST_AUTO_TEST_CASE(NntpClient_TruncatedBodyBreaksSession)
{
	Fixture f;
	f.Serve({.replies = {"222 0 <a@x>\r\npartial\r\n"}});
	Error truncated = Error::None;
	Error afterTruncation = Error::None;
	auto result = RunBlocking(f.ctx,
							  [&]() -> Awaitable<Result<void>>
							  {
								  auto opened = co_await OpenGreeted(f.ctx, f.Endpoint());
								  if (opened.has_error()) co_return opened.error();
								  NntpClient& client = *opened.value();
								  const std::array<std::string_view, 1> ids{"<a@x>"};
								  if (auto r = co_await client.SendBodyBatch(ids); r.has_error()) co_return r.error();
								  if (auto r = co_await client.ReadBodyStatus("<a@x>"); r.has_error())
									  co_return r.error();
								  if (auto body = co_await ReadBody(client); body.has_error()) truncated = body.error();
								  if (auto r = co_await Probe(client); r.has_error()) afterTruncation = r.error();
								  co_return Result<void>{};
							  }());
	BOOST_CHECK(!result.has_error());
	BOOST_CHECK(truncated == Error::ConnectionLost);
	BOOST_CHECK(afterTruncation == Error::InvalidState);
}

BOOST_AUTO_TEST_CASE(NntpClient_NonBodyStatusToBodyRequestBreaksSession)
{
	Fixture f;
	f.Serve({.replies = {"220 0 <a@x>\r\n"}});
	Error status = Error::None;
	Error afterStatus = Error::None;
	auto result = RunBlocking(f.ctx,
							  [&]() -> Awaitable<Result<void>>
							  {
								  auto opened = co_await OpenGreeted(f.ctx, f.Endpoint());
								  if (opened.has_error()) co_return opened.error();
								  NntpClient& client = *opened.value();
								  const std::array<std::string_view, 1> ids{"<a@x>"};
								  if (auto r = co_await client.SendBodyBatch(ids); r.has_error()) co_return r.error();
								  if (auto r = co_await client.ReadBodyStatus("<a@x>"); r.has_error())
									  status = r.error();
								  if (auto r = co_await Probe(client); r.has_error()) afterStatus = r.error();
								  co_return Result<void>{};
							  }());
	BOOST_CHECK(!result.has_error());
	BOOST_CHECK(status == Error::NntpUnexpectedResponse);
	BOOST_CHECK(afterStatus == Error::InvalidState);
}

BOOST_AUTO_TEST_CASE(NntpClient_BodyWithAllBytesPassesThrough)
{
	std::string payload;
	for (int i = 0; i < 256; ++i)
	{
		payload.push_back(static_cast<char>(i));
	}
	const std::string terminator = "\r\n.\r\n";
	Fixture f;
	f.Serve({.replies = {"222 0 <a@x>\r\n" + payload + terminator}});
	std::string body;
	auto result = RunBlocking(f.ctx,
							  [&]() -> Awaitable<Result<void>>
							  {
								  auto opened = co_await OpenGreeted(f.ctx, f.Endpoint());
								  if (opened.has_error()) co_return opened.error();
								  NntpClient& client = *opened.value();
								  const std::array<std::string_view, 1> ids{"<a@x>"};
								  if (auto r = co_await client.SendBodyBatch(ids); r.has_error()) co_return r.error();
								  if (auto r = co_await client.ReadBodyStatus("<a@x>"); r.has_error())
									  co_return r.error();
								  auto bytes = co_await ReadBody(client);
								  if (bytes.has_error()) co_return bytes.error();
								  body = bytes.value();
								  co_return Result<void>{};
							  }());
	BOOST_CHECK(!result.has_error());
	BOOST_CHECK(body == payload + "\r\n");
}

BOOST_AUTO_TEST_CASE(NntpClient_QuitEndsSession)
{
	Fixture f;
	f.Serve({.replies = {"205 bye\r\n"}});
	Error afterQuit = Error::None;
	auto result = RunBlocking(f.ctx,
							  [&]() -> Awaitable<Result<void>>
							  {
								  auto opened = co_await OpenGreeted(f.ctx, f.Endpoint());
								  if (opened.has_error()) co_return opened.error();
								  NntpClient& client = *opened.value();
								  if (auto r = co_await client.Quit(); r.has_error()) co_return r.error();
								  if (auto r = co_await Probe(client); r.has_error()) afterQuit = r.error();
								  co_return Result<void>{};
							  }());
	BOOST_CHECK(!result.has_error());
	BOOST_CHECK(afterQuit == Error::InvalidState);
}

BOOST_AUTO_TEST_CASE(NntpClient_AbortFromAnotherThreadCancelsOperation)
{
	Fixture f;
	f.Serve({.hold = true});
	std::thread aborter;
	Error error = Error::None;
	auto result = RunBlocking(f.ctx,
							  [&]() -> Awaitable<Result<void>>
							  {
								  auto opened = co_await OpenGreeted(f.ctx, f.Endpoint());
								  if (opened.has_error()) co_return opened.error();
								  aborter = std::thread{[client = opened.value()]
														{
															std::this_thread::sleep_for(200ms);
															client->Abort();
														}};
								  if (auto r = co_await Probe(*opened.value()); r.has_error()) error = r.error();
								  co_return Result<void>{};
							  }());
	aborter.join();
	BOOST_CHECK(!result.has_error());
	BOOST_CHECK(error == Error::Canceled);
}

BOOST_AUTO_TEST_CASE(NntpClient_ReconnectUsesNewSession)
{
	Fixture f;
	f.Serve({});
	auto result = RunBlocking(f.ctx,
							  [&]() -> Awaitable<Result<void>>
							  {
								  {
									  auto first = co_await OpenGreeted(f.ctx, f.Endpoint());
									  if (first.has_error()) co_return first.error();
								  }
								  f.Serve({.replies = {"200 posting allowed\r\n"}});
								  auto second = co_await OpenGreeted(f.ctx, f.Endpoint());
								  if (second.has_error()) co_return second.error();
								  co_return co_await Probe(*second.value());
							  }());
	BOOST_CHECK(!result.has_error());
}

BOOST_AUTO_TEST_CASE(NntpClient_LineBreakInArgumentsRejectedBeforeSending)
{
	Fixture f;
	f.Serve({.replies = {"201 posting ok\r\n"}});
	Error group = Error::None;
	Error password = Error::None;
	Error modeAfter = Error::None;
	auto result =
		RunBlocking(f.ctx,
					[&]() -> Awaitable<Result<void>>
					{
						auto opened = co_await OpenGreeted(f.ctx, f.Endpoint());
						if (opened.has_error()) co_return opened.error();
						NntpClient& client = *opened.value();
						if (auto r = co_await client.JoinGroup("alt\r\ntest"); r.has_error()) group = r.error();
						if (auto r = co_await client.Command("AUTHINFO PASS ", std::string_view{"pa\0ss", 5}); r.has_error())
							password = r.error();
						if (auto r = co_await Probe(client); r.has_error()) modeAfter = r.error();
						co_return Result<void>{};
					}());
	BOOST_CHECK(!result.has_error());
	BOOST_CHECK(group == Error::ProtocolViolation);
	BOOST_CHECK(password == Error::ProtocolViolation);
	BOOST_CHECK(modeAfter == Error::None);
}

BOOST_AUTO_TEST_CASE(NntpClient_OverlongArgumentsRejectedBeforeSending)
{
	Fixture f;
	f.Serve({.replies = {"211 1 1 1 alt.test\r\n"}});
	Error group = Error::None;
	Error longCommand = Error::None;
	Error groupAfter = Error::None;
	auto result = RunBlocking(f.ctx,
							  [&]() -> Awaitable<Result<void>>
							  {
								  auto opened = co_await OpenGreeted(f.ctx, f.Endpoint());
								  if (opened.has_error()) co_return opened.error();
								  NntpClient& client = *opened.value();
								  if (auto r = co_await client.JoinGroup(std::string(498, 'g')); r.has_error())
									  group = r.error();
								  if (auto r = co_await client.Command("AUTHINFO USER ", std::string(497, 'u')); r.has_error())
									  longCommand = r.error();
								  if (auto r = co_await client.JoinGroup("alt.test"); r.has_error())
									  groupAfter = r.error();
								  co_return Result<void>{};
							  }());
	BOOST_CHECK(!result.has_error());
	BOOST_CHECK(group == Error::ProtocolViolation);
	BOOST_CHECK(longCommand == Error::ProtocolViolation);
	BOOST_CHECK(groupAfter == Error::None);
}

BOOST_AUTO_TEST_CASE(NntpClient_LineBreakInMessageIdRejectedBeforeSending)
{
	Fixture f;
	f.Serve({.replies = {"201 posting ok\r\n"}});
	Error batch = Error::None;
	Error modeAfter = Error::None;
	auto result = RunBlocking(f.ctx,
							  [&]() -> Awaitable<Result<void>>
							  {
								  auto opened = co_await OpenGreeted(f.ctx, f.Endpoint());
								  if (opened.has_error()) co_return opened.error();
								  NntpClient& client = *opened.value();
								  const std::array<std::string_view, 1> ids{"<a@x>\r\nQUIT"};
								  if (auto r = co_await client.SendBodyBatch(ids); r.has_error()) batch = r.error();
								  if (auto r = co_await Probe(client); r.has_error()) modeAfter = r.error();
								  co_return Result<void>{};
							  }());
	BOOST_CHECK(!result.has_error());
	BOOST_CHECK(batch == Error::ProtocolViolation);
	BOOST_CHECK(modeAfter == Error::None);
}

BOOST_AUTO_TEST_CASE(NntpClient_HighBytesInArgumentsAndReplyAreKeptAsIs)
{
	Fixture f;
	f.Serve({.replies = {"381 password required\r\n", "281 welcome\r\n", "211 1 1 1 alt.\xE9t\xE9\r\n",
						 "222 0 <\x82\xA0@x> body\xE9\r\nline\r\n.\r\n"}});
	std::string body;
	auto result = RunBlocking(f.ctx,
							  [&]() -> Awaitable<Result<void>>
							  {
								  auto opened = co_await OpenGreeted(f.ctx, f.Endpoint());
								  if (opened.has_error()) co_return opened.error();
								  NntpClient& client = *opened.value();
								  if (auto r = co_await client.Command("AUTHINFO USER ", "\xE9user"); r.has_error())
									  co_return r.error();
								  if (auto r = co_await client.Command("AUTHINFO PASS ", "\x82\xA0"); r.has_error())
									  co_return r.error();
								  if (auto r = co_await client.JoinGroup("alt.\xE9t\xE9"); r.has_error())
									  co_return r.error();
								  const std::array<std::string_view, 1> ids{"<\x82\xA0@x>"};
								  if (auto r = co_await client.SendBodyBatch(ids); r.has_error()) co_return r.error();
								  if (auto r = co_await client.ReadBodyStatus("<\x82\xA0@x>"); r.has_error())
									  co_return r.error();
								  auto bytes = co_await ReadBody(client);
								  if (bytes.has_error()) co_return bytes.error();
								  body = bytes.value();
								  co_return Result<void>{};
							  }());
	BOOST_CHECK(!result.has_error());
	BOOST_CHECK_EQUAL(body, "line\r\n");
}

BOOST_AUTO_TEST_CASE(NntpClient_LargeBodyStreamsThroughBoundedBuffer)
{
	std::string payload;
	for (int i = 0; i < 20000; ++i)
	{
		payload += "0123456789abcdef\r\n";
	}
	Fixture f;
	f.Serve({.replies = {"222 0 <a@x>\r\n" + payload + ".\r\n"}});
	std::string body;
	auto result = RunBlocking(f.ctx,
							  [&]() -> Awaitable<Result<void>>
							  {
								  auto opened = co_await OpenGreeted(f.ctx, f.Endpoint());
								  if (opened.has_error()) co_return opened.error();
								  NntpClient& client = *opened.value();
								  const std::array<std::string_view, 1> ids{"<a@x>"};
								  if (auto r = co_await client.SendBodyBatch(ids); r.has_error()) co_return r.error();
								  if (auto r = co_await client.ReadBodyStatus("<a@x>"); r.has_error())
									  co_return r.error();
								  auto bytes = co_await ReadBody(client);
								  if (bytes.has_error()) co_return bytes.error();
								  body = bytes.value();
								  co_return Result<void>{};
							  }());
	BOOST_CHECK(!result.has_error());
	BOOST_CHECK(body == payload);
}

BOOST_AUTO_TEST_CASE(NntpClient_FullBufferWithoutConsumeIsProtocolViolation)
{
	Fixture f;
	f.Serve({.replies = {"222 0 <a@x>\r\n" + std::string(ReadBuffer::CAPACITY * 2, 'x')}, .hold = true});
	Error full = Error::None;
	auto result = RunBlocking(f.ctx,
							  [&]() -> Awaitable<Result<void>>
							  {
								  auto opened = co_await OpenGreeted(f.ctx, f.Endpoint());
								  if (opened.has_error()) co_return opened.error();
								  NntpClient& client = *opened.value();
								  const std::array<std::string_view, 1> ids{"<a@x>"};
								  if (auto r = co_await client.SendBodyBatch(ids); r.has_error()) co_return r.error();
								  if (auto r = co_await client.ReadBodyStatus("<a@x>"); r.has_error())
									  co_return r.error();
								  for (int i = 0; i < 100000 && full == Error::None; ++i)
								  {
									  if (auto r = co_await client.Fill(); r.has_error()) full = r.error();
								  }
								  co_return Result<void>{};
							  }());
	BOOST_CHECK(!result.has_error());
	BOOST_CHECK(full == Error::ProtocolViolation);
}

BOOST_AUTO_TEST_CASE(NntpClient_OverlongStatusLineIsProtocolViolation)
{
	Fixture f;
	f.Serve({.greeting = "200 " + std::string(2000, 'x') + "\r\n"});
	auto result = RunBlocking(f.ctx,
							  [&f]() -> Awaitable<Result<void>>
							  {
								  auto opened = co_await OpenGreeted(f.ctx, f.Endpoint());
								  if (opened.has_error()) co_return opened.error();
								  co_return Result<void>{};
							  }());
	BOOST_CHECK(result.has_error() && result.error() == Error::ProtocolViolation);
}

namespace
{

/** Replays scripted bytes and keeps what the client sends; no socket is involved. */
class FakeTransport final : public Transport
{
public:
	explicit FakeTransport(std::string input) : m_input(std::move(input)) {}

	void SetReadCap(std::optional<std::chrono::steady_clock::time_point>) override {}
	Awaitable<Result<size_t>> Read(MutableBuffer buffer) override
	{
		if (m_position == m_input.size())
		{
			co_return Error::ConnectionLost;
		}
		const size_t count = std::min(buffer.size(), m_input.size() - m_position);
		std::memcpy(buffer.data(), m_input.data() + m_position, count);
		m_position += count;
		co_return count;
	}

	Awaitable<Result<void>> Send(ConstBuffer buffer) override
	{
		m_sent.append(static_cast<const char*>(buffer.data()), buffer.size());
		co_return Result<void>{};
	}

	void Cancel() noexcept override { ++m_cancels; }

	std::string m_sent;
	int m_cancels{0};

private:
	std::string m_input;
	size_t m_position{0};
};

} // namespace

// The client depends on the Transport port only: a scripted stream is enough to run a command.
BOOST_AUTO_TEST_CASE(NntpClient_RunsCommandOnTransportPort)
{
	asio::io_context ctx;
	auto transport = std::make_shared<FakeTransport>("200 ready\r\n211 1 1 1 alt.test\r\n");
	auto client = std::make_shared<NntpClient>(transport);
	const auto result = RunBlocking(ctx,
									[client]() -> Awaitable<Result<void>>
									{
										if (auto greeted = co_await client->ReadReply(); greeted.has_error())
											co_return greeted.error();
										co_return co_await client->JoinGroup("alt.test");
									}());
	BOOST_REQUIRE(!result.has_error());
	BOOST_CHECK_EQUAL(transport->m_sent, "GROUP alt.test\r\n");
}

BOOST_AUTO_TEST_CASE(NntpClient_AbortCancelsTransport)
{
	auto transport = std::make_shared<FakeTransport>("");
	NntpClient client(transport);
	client.Abort();
	BOOST_CHECK_EQUAL(transport->m_cancels, 1);
}

BOOST_AUTO_TEST_CASE(NntpClient_EndOfTransportIsConnectionLost)
{
	asio::io_context ctx;
	auto client = std::make_shared<NntpClient>(std::make_shared<FakeTransport>(""));
	const auto result = RunBlocking(ctx,
									[client]() -> Awaitable<Result<void>>
									{
										if (auto reply = co_await client->ReadReply(); reply.has_error())
											co_return reply.error();
										co_return Result<void>{};
									}());
	BOOST_REQUIRE(result.has_error());
	BOOST_CHECK(result.error() == Error::ConnectionLost);
}

BOOST_AUTO_TEST_SUITE_END()
