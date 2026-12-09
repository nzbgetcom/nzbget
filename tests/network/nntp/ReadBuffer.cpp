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

#include <cstring>

#include "ReadBuffer.h"

using namespace network;
using namespace network::nntp;

namespace
{

void Append(ReadBuffer& buffer, std::string_view text)
{
	std::span<char> space = buffer.Prepare();
	std::memcpy(space.data(), text.data(), text.size());
	buffer.Commit(text.size());
}

std::string_view Pending(ReadBuffer& buffer)
{
	const std::span<char> pending = buffer.Pending();
	return {pending.data(), pending.size()};
}

} // namespace

BOOST_AUTO_TEST_SUITE(NetworkTest)

BOOST_AUTO_TEST_CASE(ReadBuffer_EmptyOffersFullCapacity)
{
	ReadBuffer buffer;
	BOOST_CHECK_EQUAL(buffer.Pending().size(), 0u);
	BOOST_CHECK_EQUAL(buffer.Prepare().size(), ReadBuffer::CAPACITY);
}

BOOST_AUTO_TEST_CASE(ReadBuffer_ConsumeKeepsRest)
{
	ReadBuffer buffer;
	Append(buffer, "abc");
	buffer.Consume(1);
	BOOST_CHECK(Pending(buffer) == "bc");
}

BOOST_AUTO_TEST_CASE(ReadBuffer_ConsumeBeyondPendingIsClamped)
{
	ReadBuffer buffer;
	Append(buffer, "abc");
	buffer.Consume(10);
	BOOST_CHECK_EQUAL(buffer.Pending().size(), 0u);
	BOOST_CHECK_EQUAL(buffer.Prepare().size(), ReadBuffer::CAPACITY);
}

BOOST_AUTO_TEST_CASE(ReadBuffer_PrepareKeepsPendingInPlaceWithRoomAtTail)
{
	ReadBuffer buffer;
	Append(buffer, "abcd");
	buffer.Consume(2);
	BOOST_CHECK_EQUAL(buffer.Prepare().size(), ReadBuffer::CAPACITY - 4);
	BOOST_CHECK(Pending(buffer) == "cd");
}

BOOST_AUTO_TEST_CASE(ReadBuffer_PrepareCompactsPendingWhenTailIsNearlyFull)
{
	ReadBuffer buffer;
	const std::string text(ReadBuffer::CAPACITY - 1000, 'x');
	Append(buffer, text);
	buffer.Consume(500);
	BOOST_CHECK_EQUAL(buffer.Prepare().size(), 1500u);
	BOOST_CHECK(Pending(buffer) == std::string_view(text).substr(500));
}

BOOST_AUTO_TEST_CASE(ReadBuffer_PrepareResetsWhenDrained)
{
	ReadBuffer buffer;
	Append(buffer, "abcd");
	buffer.Consume(4);
	BOOST_CHECK_EQUAL(buffer.Prepare().size(), ReadBuffer::CAPACITY);
	BOOST_CHECK_EQUAL(buffer.Pending().size(), 0u);
}

BOOST_AUTO_TEST_CASE(ReadBuffer_FullBufferHasNoSpace)
{
	ReadBuffer buffer;
	buffer.Commit(ReadBuffer::CAPACITY);
	BOOST_CHECK(buffer.Prepare().empty());
	BOOST_CHECK_EQUAL(buffer.Pending().size(), ReadBuffer::CAPACITY);
}

BOOST_AUTO_TEST_CASE(ReadBuffer_CommitBeyondCapacityIsClamped)
{
	ReadBuffer buffer;
	buffer.Commit(ReadBuffer::CAPACITY + 1);
	BOOST_CHECK_EQUAL(buffer.Pending().size(), ReadBuffer::CAPACITY);
}

BOOST_AUTO_TEST_SUITE_END()
