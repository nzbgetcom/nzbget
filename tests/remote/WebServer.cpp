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
#include <format>
#include <memory>
#include <string>

#include "WebServer.h"

BOOST_AUTO_TEST_SUITE(RemoteTest)

namespace
{

struct WebRequestResult
{
	bool hasUnreadBody;
	bool keepAlive;
};

WebRequestResult RunWebRequest(const std::string& requestData, bool discardBody = false)
{
	boost::asio::io_context ioContext;
	boost::asio::ip::tcp::acceptor acceptor(ioContext,
		boost::asio::ip::tcp::endpoint(boost::asio::ip::make_address("127.0.0.1"), 0));
	boost::asio::ip::tcp::socket client(ioContext);
	client.connect(acceptor.local_endpoint());
	boost::asio::ip::tcp::socket accepted = acceptor.accept();

	auto connection = std::make_unique<Connection>(accepted.release(), false);
	connection->SetTimeout(1);

	boost::asio::write(client, boost::asio::buffer(requestData));

	WebProcessor processor;
	processor.SetConnection(connection.get());
	processor.SetUrl("/logout");
	processor.SetHttpMethod(WebProcessor::hmGet);
	processor.Execute();

	if (discardBody)
	{
		// The client sends no body; close it so an attempt to drain fails immediately.
		boost::system::error_code ec;
		client.close(ec);
		processor.DiscardUnreadBody();
	}

	return {processor.HasUnreadBody(), processor.GetKeepAlive()};
}

const char* const BODY = "GET /hidden HTTP/1.1\r\nConnection: keep-alive\r\n\r\n";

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

BOOST_AUTO_TEST_CASE(OverlongHeader)
{
	const std::string request = std::format(
		"Connection: keep-alive\r\nX-Pad: {}Content-Length: 48\r\n\r\n{}",
		std::string(1023 - 7, 'a'), BODY);
	const WebRequestResult result = RunWebRequest(request);

	BOOST_CHECK(!result.keepAlive);
	BOOST_CHECK(!result.hasUnreadBody);
}

BOOST_AUTO_TEST_CASE(NulHeader)
{
	const std::string request =
		std::format("{}{}", std::string("Connection: keep-alive\r\nX-Test: a\0b\r\n\r\n", 39), BODY);
	const WebRequestResult result = RunWebRequest(request);

	BOOST_CHECK(!result.keepAlive);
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
	const std::string request =
		"Connection: keep-alive\r\nContent-Length: 67108865\r\n\r\n";
	const WebRequestResult result = RunWebRequest(request);

	BOOST_CHECK(!result.keepAlive);
	BOOST_CHECK(result.hasUnreadBody);
}

BOOST_AUTO_TEST_CASE(OversizedBody)
{
	const std::string request =
		"Connection: keep-alive\r\nContent-Length: 67108865\r\n\r\n";
	const WebRequestResult result = RunWebRequest(request, true);

	BOOST_CHECK(!result.keepAlive);
	BOOST_CHECK(result.hasUnreadBody);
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
