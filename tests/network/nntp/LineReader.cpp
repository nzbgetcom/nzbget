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

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/io_context.hpp>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "../TestSupport.h"
#include "daemon/network/TcpTransport.h"
#include "daemon/network/nntp/LineReader.h"
#include "daemon/network/nntp/ReadBuffer.h"

using namespace network;
using namespace network::nntp;
using namespace std::chrono_literals;

BOOST_AUTO_TEST_SUITE(NetworkTest)

namespace
{

std::string_view View(ReadBuffer& buffer)
{
	const std::span<char> pending = buffer.Pending();
	return {pending.data(), pending.size()};
}

/// Delivers @p chunks one after another through read calls; the second read sees the rest of the same line.
class ChunkedTransport final : public Transport
{
public:
	explicit ChunkedTransport(std::vector<std::string> chunks, bool inputReady = false)
		: m_chunks{std::move(chunks)}, m_inputReady{inputReady}
	{
	}

	bool HasBufferedInput() noexcept override { return m_inputReady; }
	void SetReadCap(std::optional<std::chrono::steady_clock::time_point>) override {}
	Awaitable<Result<size_t>> Read(MutableBuffer buffer) override
	{
		if (m_index >= m_chunks.size())
		{
			co_return Error::ConnectionLost;
		}
		const std::string& chunk = m_chunks[m_index];
		const size_t count = std::min(chunk.size() - m_offset, buffer.size());
		std::memcpy(buffer.data(), chunk.data() + m_offset, count);
		m_offset += count;
		if (m_offset == chunk.size())
		{
			++m_index;
			m_offset = 0;
		}
		co_return count;
	}
	Awaitable<Result<void>> Send(ConstBuffer) override { co_return Result<void>{}; }
	Awaitable<Result<void>> Close() override { co_return Result<void>{}; }
	tcp::endpoint LocalEndpoint() override { return tcp::endpoint{}; }
	void Cancel() noexcept override {}

private:
	std::vector<std::string> m_chunks;
	bool m_inputReady{false};
	size_t m_index{0};
	size_t m_offset{0};
};

// The first read claims one byte more than the space it was given; later reads see EOF.
class OversizedTransport final : public Transport
{
public:
	void SetReadCap(std::optional<std::chrono::steady_clock::time_point>) override {}
	Awaitable<Result<size_t>> Read(MutableBuffer buffer) override
	{
		const size_t claimed = m_first ? buffer.size() + 1 : 0;
		m_first = false;
		co_return claimed;
	}
	Awaitable<Result<void>> Send(ConstBuffer) override { co_return Result<void>{}; }
	Awaitable<Result<void>> Close() override { co_return Result<void>{}; }
	tcp::endpoint LocalEndpoint() override { return tcp::endpoint{}; }
	void Cancel() noexcept override {}

private:
	bool m_first{true};
};

} // namespace

BOOST_AUTO_TEST_CASE(LineReader_TakeLineHandlesLfCrlfEmptyAndIncomplete)
{
	ReadBuffer buffer;
	constexpr std::string_view INPUT = "one\r\ntwo\n\r\nthree";

	auto space = buffer.Prepare();
	BOOST_REQUIRE(space.size() >= INPUT.size());
	std::memcpy(space.data(), INPUT.data(), INPUT.size());
	buffer.Commit(INPUT.size());

	auto line = TakeLine(buffer, 16);
	BOOST_REQUIRE(line.status == LineStatus::Complete);
	BOOST_CHECK(line.text == "one");

	line = TakeLine(buffer, 16);
	BOOST_REQUIRE(line.status == LineStatus::Complete);
	BOOST_CHECK(line.text == "two");

	line = TakeLine(buffer, 16);
	BOOST_REQUIRE(line.status == LineStatus::Complete);
	BOOST_CHECK(line.text.empty());

	line = TakeLine(buffer, 16);
	BOOST_CHECK(line.status == LineStatus::NeedMore);
	BOOST_CHECK(line.text.empty());
	BOOST_CHECK(View(buffer) == "three");
}

BOOST_AUTO_TEST_CASE(LineReader_TakeLineTooLong)
{
	ReadBuffer buffer;
	constexpr std::string_view COMPLETE = "0123456789\r\n";

	auto space = buffer.Prepare();
	BOOST_REQUIRE(space.size() >= COMPLETE.size());
	std::memcpy(space.data(), COMPLETE.data(), COMPLETE.size());
	buffer.Commit(COMPLETE.size());

	auto line = TakeLine(buffer, 4);
	BOOST_CHECK(line.status == LineStatus::TooLong);
	BOOST_CHECK(line.text.empty());
	BOOST_CHECK(View(buffer).empty());

	constexpr std::string_view INCOMPLETE = "0123456789";
	space = buffer.Prepare();
	BOOST_REQUIRE(space.size() >= INCOMPLETE.size());
	std::memcpy(space.data(), INCOMPLETE.data(), INCOMPLETE.size());
	buffer.Commit(INCOMPLETE.size());

	line = TakeLine(buffer, 4);
	BOOST_CHECK(line.status == LineStatus::TooLong);
	BOOST_CHECK(View(buffer).empty());
}

BOOST_AUTO_TEST_CASE(LineReader_TakeLineTooLongKeepsFollowingLines)
{
	ReadBuffer buffer;
	constexpr std::string_view INPUT = "0123456789\r\nOK\r\n";

	auto space = buffer.Prepare();
	BOOST_REQUIRE(space.size() >= INPUT.size());
	std::memcpy(space.data(), INPUT.data(), INPUT.size());
	buffer.Commit(INPUT.size());

	const auto line = TakeLine(buffer, 4);
	BOOST_CHECK(line.status == LineStatus::TooLong);
	BOOST_CHECK(View(buffer) == "OK\r\n");
}

BOOST_AUTO_TEST_CASE(LineReader_TakeLineLengthBoundary)
{
	ReadBuffer buffer;
	constexpr std::string_view INPUT = "abcd\r\nabcde\r\n";

	auto space = buffer.Prepare();
	BOOST_REQUIRE(space.size() >= INPUT.size());
	std::memcpy(space.data(), INPUT.data(), INPUT.size());
	buffer.Commit(INPUT.size());

	auto line = TakeLine(buffer, 4);
	BOOST_REQUIRE(line.status == LineStatus::Complete);
	BOOST_CHECK(line.text == "abcd");

	line = TakeLine(buffer, 4);
	BOOST_CHECK(line.status == LineStatus::TooLong);
	BOOST_CHECK(View(buffer).empty());
}

BOOST_AUTO_TEST_CASE(LineReader_ReadLineSplitAcrossReads)
{
	asio::io_context ctx;
	ChunkedTransport transport({"one\r", "\nnext\r\n"});
	ReadBuffer buffer;

	auto result = RunBlocking(ctx, ReadLine(transport, buffer, 64));

	BOOST_REQUIRE(result);
	BOOST_CHECK(result.value().line == "one");
	BOOST_CHECK(View(buffer) == "next\r\n");
}

BOOST_AUTO_TEST_CASE(LineReader_ReadLineReportsWhetherItWaited)
{
	asio::io_context ctx;
	ChunkedTransport transport({"one\r\ntwo\r\n"});
	ReadBuffer buffer;

	auto first = RunBlocking(ctx, ReadLine(transport, buffer, 64));
	BOOST_REQUIRE(first);
	BOOST_CHECK(first.value().line == "one");
	BOOST_CHECK(first.value().waited);

	auto second = RunBlocking(ctx, ReadLine(transport, buffer, 64));
	BOOST_REQUIRE(second);
	BOOST_CHECK(second.value().line == "two");
	BOOST_CHECK(!second.value().waited);

	// Bytes already waiting in transport storage do not make the line an idle wait.
	ChunkedTransport ready({"three\r\n"}, true);
	ReadBuffer readyBuffer;
	auto third = RunBlocking(ctx, ReadLine(ready, readyBuffer, 64));
	BOOST_REQUIRE(third);
	BOOST_CHECK(third.value().line == "three");
	BOOST_CHECK(!third.value().waited);
}

BOOST_AUTO_TEST_CASE(LineReader_RejectsTransportReadBeyondOfferedSpace)
{
	asio::io_context ctx;
	OversizedTransport transport;
	ReadBuffer buffer;
	auto result = RunBlocking(ctx, ReadLine(transport, buffer, 2 * ReadBuffer::CAPACITY));

	BOOST_REQUIRE(!result);
	BOOST_CHECK(result.error() == Error::ProtocolViolation);
	BOOST_CHECK(buffer.Pending().size() <= ReadBuffer::CAPACITY);
}

BOOST_AUTO_TEST_SUITE_END()
