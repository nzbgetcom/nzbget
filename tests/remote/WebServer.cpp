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
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */


#include "nzbget.h"

#include <boost/test/unit_test.hpp>
#include <boost/asio/buffer.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/read.hpp>
#include <boost/asio/write.hpp>
#include <algorithm>
#include <array>
#include <format>
#include <memory>
#include <ranges>
#include <string>
#include <string_view>
#include <thread>

#include "RemoteServer.h"
#include "WebServer.h"

BOOST_AUTO_TEST_SUITE(RemoteTest)

namespace
{

struct WebRequestResult
{
	bool hasUnreadBody;
	bool keepAlive;
	std::string response;
};

WebRequestResult RunWebRequest(const std::string& requestData, bool discardBody = false, bool closeWrite = false)
{
	boost::asio::io_context ioContext;
	boost::asio::ip::tcp::acceptor acceptor(ioContext,
		boost::asio::ip::tcp::endpoint(boost::asio::ip::make_address("127.0.0.1"), 0));
	boost::asio::ip::tcp::socket client(ioContext);
	client.connect(acceptor.local_endpoint());
	boost::asio::ip::tcp::socket accepted = acceptor.accept();

	auto connection = std::make_unique<Connection>(accepted.release(), false);
	connection->SetTimeout(1);

	// Write concurrently so large requests never depend on the OS socket buffer size.
	std::thread writer([&client, &requestData, closeWrite]
	{
		boost::system::error_code ec;
		boost::asio::write(client, boost::asio::buffer(requestData), ec);
		if (closeWrite)
		{
			client.shutdown(boost::asio::ip::tcp::socket::shutdown_send, ec);
		}
	});

	WebProcessor processor;
	processor.SetConnection(connection.get());
	processor.SetUrl("/logout");
	processor.SetHttpMethod(WebProcessor::hmGet);
	processor.Execute();

	if (discardBody)
	{
		writer.join();
		// The client sends no body; close it so an attempt to drain fails immediately.
		boost::system::error_code ec;
		client.close(ec);
		processor.DiscardUnreadBody();
		return {processor.HasUnreadBody(), processor.GetKeepAlive(), {}};
	}

	WebRequestResult result{processor.HasUnreadBody(), processor.GetKeepAlive(), {}};
	if (!result.keepAlive)
	{
		// Flush the answer before closing, as the server does, in case part of a rejected request is unread.
		connection->SetGracefull(true);
		connection->Disconnect();
	}
	writer.join();

	if (!result.keepAlive)
	{
		boost::system::error_code ec;
		boost::asio::read(client, boost::asio::dynamic_buffer(result.response), ec);
	}
	return result;
}

std::string RunServerRequest(const std::string& requestData)
{
	boost::asio::io_context ioContext;
	boost::asio::ip::tcp::acceptor acceptor(ioContext,
		boost::asio::ip::tcp::endpoint(boost::asio::ip::make_address("127.0.0.1"), 0));
	boost::asio::ip::tcp::socket client(ioContext);
	client.connect(acceptor.local_endpoint());
	auto connection = std::make_unique<Connection>(acceptor.accept().release(), false);
	connection->SetTimeout(1);
	boost::asio::write(client, boost::asio::buffer(requestData));

	RequestProcessor processor;
	processor.SetTls(false);
	processor.SetConnection(std::move(connection));
	processor.Run();

	boost::system::error_code ec;
	std::string answer;
	boost::asio::read(client, boost::asio::dynamic_buffer(answer), ec); // until the connection is closed
	return answer;
}

const char* const BODY = "GET /hidden HTTP/1.1\r\nConnection: keep-alive\r\n\r\n";
constexpr size_t REQUEST_LINE_LIMIT = 8 * 1024;
constexpr size_t HEADER_LIMIT = 8 * 1024;
constexpr size_t COOKIE_LIMIT = 8 * 1024;
constexpr int64_t BODY_LIMIT = 64 * 1024 * 1024;

}

BOOST_AUTO_TEST_CASE(LongRequestLineAccepted)
{
	// 8000 octets including CRLF, the minimum RFC 9112 recommends supporting.
	const std::string answer = RunServerRequest(
		std::format("GET /logout?{} HTTP/1.1\r\n\r\n", std::string(7977, 'a')));

	BOOST_CHECK(answer.starts_with("HTTP/1.1 401 "));
}

BOOST_AUTO_TEST_CASE(OverlongRequestLine)
{
	const std::string answer = RunServerRequest(
		std::format("GET /{} HTTP/1.1\r\n\r\n", std::string(REQUEST_LINE_LIMIT + 1000, 'a')));

	BOOST_CHECK(answer.starts_with("HTTP/1.1 414 "));
}

BOOST_AUTO_TEST_CASE(RequestLineWithControlCharacter)
{
	for (const char control : {'\0', '\r', '\t', '\x7f'})
	{
		const std::string answer = RunServerRequest(
			std::format("GET /a{}b HTTP/1.1\r\n\r\n", control));

		BOOST_CHECK(answer.starts_with("HTTP/1.1 400 "));
	}
}

BOOST_AUTO_TEST_CASE(NonPostBodyPending)
{
	const std::string request = std::format("Connection: keep-alive\r\nContent-Length: 48\r\n\r\n{}", BODY);
	const WebRequestResult result = RunWebRequest(request);

	BOOST_CHECK(result.hasUnreadBody);
	BOOST_CHECK(result.keepAlive);
}

BOOST_AUTO_TEST_CASE(ContentLengthNoSpace)
{
	const std::string request = std::format("Connection: keep-alive\r\nContent-Length:48\r\n\r\n{}", BODY);
	const WebRequestResult result = RunWebRequest(request);

	BOOST_CHECK(result.hasUnreadBody);
}

BOOST_AUTO_TEST_CASE(ConflictingContentLength)
{
	const std::string request =
		std::format("Connection: keep-alive\r\nContent-Length: 48\r\nContent-Length: 49\r\n\r\n{}", BODY);
	const WebRequestResult result = RunWebRequest(request);

	BOOST_CHECK(!result.keepAlive);
}

BOOST_AUTO_TEST_CASE(TransferEncodingRejected)
{
	const std::string request =
		std::format("Connection: keep-alive\r\nTransfer-Encoding: chunked\r\n\r\n{}", BODY);
	const WebRequestResult result = RunWebRequest(request);

	BOOST_CHECK(!result.keepAlive);
}

BOOST_AUTO_TEST_CASE(PostWithoutContent)
{
	for (const char* header : {"Content-Length: 0", "Transfer-Encoding: chunked"})
	{
		boost::asio::io_context ioContext;
		boost::asio::ip::tcp::acceptor acceptor(ioContext,
			boost::asio::ip::tcp::endpoint(boost::asio::ip::make_address("127.0.0.1"), 0));
		boost::asio::ip::tcp::socket client(ioContext);
		client.connect(acceptor.local_endpoint());
		auto connection = std::make_unique<Connection>(acceptor.accept().release(), false);
		connection->SetTimeout(1);
		boost::asio::write(client, boost::asio::buffer(std::format("Connection: keep-alive\r\n{}\r\n\r\n", header)));

		WebProcessor processor;
		processor.SetConnection(connection.get());
		processor.SetUrl("/jsonrpc");
		processor.SetHttpMethod(WebProcessor::hmPost);
		processor.Execute();
		BOOST_CHECK(!processor.GetKeepAlive());
		connection->Disconnect();

		boost::system::error_code ec;
		std::string answer;
		boost::asio::read(client, boost::asio::dynamic_buffer(answer), ec); // until the connection is closed
		BOOST_CHECK(answer.starts_with("HTTP/1.1 400 "));
	}
}

BOOST_AUTO_TEST_CASE(MalformedContentLength)
{
	const std::string request =
		std::format("Connection: keep-alive\r\nContent-Length: abc\r\n\r\n{}", BODY);
	const WebRequestResult result = RunWebRequest(request);

	BOOST_CHECK(!result.keepAlive);
}

BOOST_AUTO_TEST_CASE(HeaderAtLimit)
{
	const std::string request = std::format(
		"Connection: keep-alive\r\nX-Pad: {}\r\nContent-Length: 48\r\n\r\n{}",
		std::string(HEADER_LIMIT - 10, 'a'), BODY);
	const WebRequestResult result = RunWebRequest(request);

	BOOST_CHECK(result.keepAlive);
	BOOST_CHECK(result.hasUnreadBody);
}

BOOST_AUTO_TEST_CASE(OverlongHeader)
{
	const std::string request = std::format(
		"Connection: keep-alive\r\nX-Pad: {}Content-Length: 48\r\n\r\n{}",
		std::string(HEADER_LIMIT, 'a'), BODY);
	const WebRequestResult result = RunWebRequest(request);

	BOOST_CHECK(!result.keepAlive);
	BOOST_CHECK(!result.hasUnreadBody);
}

BOOST_AUTO_TEST_CASE(LongCookies)
{
	// Covers lengths around the old 1 KiB line buffer.
	for (size_t size : std::views::iota(size_t{900}, size_t{1100}))
	{
		const std::string request = std::format(
			"Connection: keep-alive\r\nCookie: other={}; last=1\r\nContent-Length: 48\r\n\r\n{}",
			std::string(size, 'a'), BODY);
		const WebRequestResult result = RunWebRequest(request);

		BOOST_CHECK(result.keepAlive);
		BOOST_CHECK(result.hasUnreadBody);
	}
}

BOOST_AUTO_TEST_CASE(CookieHeaderWhitespace)
{
	for (const std::string_view prefix : {"Cookie:", "Cookie: ", "Cookie:\t", "Cookie: \t "})
	{
		const std::string request = std::format(
			"Connection: keep-alive\r\n{}long={} \t\r\nContent-Length: 48\r\n\r\n{}",
			prefix, std::string(1200, 'a'), BODY);
		const WebRequestResult result = RunWebRequest(request);

		BOOST_CHECK(result.keepAlive);
		BOOST_CHECK(result.hasUnreadBody);
	}
}

BOOST_AUTO_TEST_CASE(MultipleCookieHeaders)
{
	const WebRequestResult result = RunWebRequest(std::format(
		"Connection: keep-alive\r\nCookie: a={}\r\nCookie: b={}\r\n\r\n",
		std::string(4000, 'a'), std::string(4000, 'b')));

	BOOST_CHECK(result.keepAlive);
}

BOOST_AUTO_TEST_CASE(CookieWithNul)
{
	const std::string request = std::format(
		"Connection: keep-alive\r\nCookie: {}{}\r\n\r\n",
		std::string(1200, 'a'), std::string_view("ab\0cd", 5));
	const WebRequestResult result = RunWebRequest(request);

	BOOST_CHECK(!result.keepAlive);
	BOOST_CHECK(result.response.starts_with("HTTP/1.1 400 "));
}

BOOST_AUTO_TEST_CASE(IncompleteCookie)
{
	const std::string request = std::format(
		"Connection: keep-alive\r\nCookie: {}", std::string(2000, 'a'));
	const WebRequestResult result = RunWebRequest(request, false, true);

	BOOST_CHECK(!result.keepAlive);
}

BOOST_AUTO_TEST_CASE(TooLongCookies)
{
	const std::string shortCookie = std::format("Cookie: {}\r\n", std::string(1000, 'a'));
	std::string manyShortCookies;
	std::ranges::for_each(std::views::iota(size_t{0}, size_t{9}),
		[&](size_t) { manyShortCookies += shortCookie; });

	const std::array<std::string, 4> tooLong = {
		std::format("Cookie:{}\r\n", std::string(COOKIE_LIMIT - 8, 'a')),
		std::format("Cookie: {}\r\n", std::string(COOKIE_LIMIT, 'a')),
		std::format("Cookie: {}\r\nCookie: {}\r\n", std::string(4100, 'a'), std::string(4100, 'a')),
		manyShortCookies
	};
	for (const std::string& cookies : tooLong)
	{
		const WebRequestResult result = RunWebRequest(
			std::format("Connection: keep-alive\r\n{}\r\n", cookies));

		BOOST_CHECK(!result.keepAlive);
		BOOST_CHECK(!result.hasUnreadBody);
		BOOST_CHECK(result.response.starts_with("HTTP/1.1 431 "));
	}
	const WebRequestResult accepted = RunWebRequest(std::format(
		"Connection: keep-alive\r\nCookie:{}\r\n\r\n", std::string(COOKIE_LIMIT - 9, 'a')));
	BOOST_CHECK(accepted.keepAlive);
}

BOOST_AUTO_TEST_CASE(NulHeader)
{
	const std::string request =
		std::format("{}{}", std::string("Connection: keep-alive\r\nX-Test: a\0b\r\n\r\n", 39), BODY);
	const WebRequestResult result = RunWebRequest(request);

	BOOST_CHECK(!result.keepAlive);
	BOOST_CHECK(result.response.starts_with("HTTP/1.1 400 "));
}

BOOST_AUTO_TEST_CASE(SpaceBeforeContentLength)
{
	const std::string request =
		std::format("Connection: keep-alive\r\nContent-Length : 48\r\n\r\n{}", BODY);
	const WebRequestResult result = RunWebRequest(request);

	BOOST_CHECK(!result.keepAlive);
}

BOOST_AUTO_TEST_CASE(SpaceBeforeTransferEncoding)
{
	const std::string request =
		std::format("Connection: keep-alive\r\nTransfer-Encoding : chunked\r\n\r\n{}", BODY);
	const WebRequestResult result = RunWebRequest(request);

	BOOST_CHECK(!result.keepAlive);
}

BOOST_AUTO_TEST_CASE(LeadingWhitespaceHeader)
{
	const std::string request =
		std::format("Connection: keep-alive\r\n Content-Length: 48\r\n\r\n{}", BODY);
	const WebRequestResult result = RunWebRequest(request);

	BOOST_CHECK(!result.keepAlive);
}

BOOST_AUTO_TEST_CASE(ContentLengthWhitespace)
{
	const std::string request =
		std::format("Connection: keep-alive\r\nContent-Length: \t48 \t\r\n\r\n{}", BODY);
	const WebRequestResult result = RunWebRequest(request);

	BOOST_CHECK(result.hasUnreadBody);
	BOOST_CHECK(result.keepAlive);
}

BOOST_AUTO_TEST_CASE(OversizedContentLength)
{
	const std::string request = std::format(
		"Connection: keep-alive\r\nContent-Length: {}\r\n\r\n", BODY_LIMIT + 1);
	const WebRequestResult result = RunWebRequest(request);

	BOOST_CHECK(!result.keepAlive);
	BOOST_CHECK(result.hasUnreadBody);
}

BOOST_AUTO_TEST_CASE(OversizedBody)
{
	const std::string request = std::format(
		"Connection: keep-alive\r\nContent-Length: {}\r\n\r\n", BODY_LIMIT + 1);
	const WebRequestResult result = RunWebRequest(request, true);

	BOOST_CHECK(!result.keepAlive);
	BOOST_CHECK(result.hasUnreadBody);
}

BOOST_AUTO_TEST_CASE(OversizedRequestBody)
{
	boost::asio::io_context ioContext;
	boost::asio::ip::tcp::acceptor acceptor(ioContext,
		boost::asio::ip::tcp::endpoint(boost::asio::ip::make_address("127.0.0.1"), 0));
	boost::asio::ip::tcp::socket client(ioContext);
	client.connect(acceptor.local_endpoint());
	auto connection = std::make_unique<Connection>(acceptor.accept().release(), false);
	connection->SetTimeout(1);
	boost::asio::write(client, boost::asio::buffer(std::format(
		"Connection: keep-alive\r\nContent-Length: {}\r\n\r\n", BODY_LIMIT + 1)));

	WebProcessor processor;
	processor.SetConnection(connection.get());
	processor.SetUrl("/jsonrpc");
	processor.SetHttpMethod(WebProcessor::hmPost);
	processor.Execute();
	BOOST_CHECK(!processor.GetKeepAlive());
	BOOST_CHECK(processor.HasUnreadBody());
	connection->SetGracefull(true);
	connection->Disconnect();

	boost::system::error_code ec;
	std::string answer;
	boost::asio::read(client, boost::asio::dynamic_buffer(answer), ec); // until the connection is closed
	BOOST_CHECK(answer.starts_with("HTTP/1.1 413 "));
}

BOOST_AUTO_TEST_CASE(IncompleteDrain)
{
	const std::string request =
		"Connection: keep-alive\r\nContent-Length: 48\r\n\r\n";
	const WebRequestResult result = RunWebRequest(request, true);

	BOOST_CHECK(!result.keepAlive);
	BOOST_CHECK(result.hasUnreadBody);
}

BOOST_AUTO_TEST_CASE(NormalBodyDrained)
{
	const std::string request = std::format("Connection: keep-alive\r\nContent-Length: 48\r\n\r\n{}", BODY);
	const WebRequestResult result = RunWebRequest(request, true);

	BOOST_CHECK(result.keepAlive);
	BOOST_CHECK(!result.hasUnreadBody);
}

BOOST_AUTO_TEST_SUITE_END()
