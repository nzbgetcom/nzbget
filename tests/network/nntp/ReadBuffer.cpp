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


BOOST_AUTO_TEST_CASE(ReadBuffer_StageClampedToConsumedGap)
{
	ReadBuffer buffer;
	Append(buffer, "abcd");
	buffer.Consume(2);
	const std::span<char> staged = buffer.Stage(10);
	BOOST_CHECK_EQUAL(staged.size(), 2u);
	BOOST_CHECK_EQUAL(buffer.DecodeDest().size(), 2u);
	BOOST_CHECK(Pending(buffer) == "cd");
}

BOOST_AUTO_TEST_CASE(ReadBuffer_StageBeforeConsumeStagesNothing)
{
	ReadBuffer buffer;
	Append(buffer, "abcd");
	BOOST_CHECK_EQUAL(buffer.Stage(2).size(), 0u);
	BOOST_CHECK_EQUAL(buffer.DecodeDest().size(), 4u);
}

BOOST_AUTO_TEST_CASE(ReadBuffer_StageAccumulates)
{
	ReadBuffer buffer;
	Append(buffer, "abcdef");
	buffer.Consume(4);
	const std::span<char> first = buffer.Stage(1);
	const std::span<char> second = buffer.Stage(2);
	BOOST_CHECK_EQUAL(first.size(), 1u);
	BOOST_CHECK_EQUAL(second.size(), 2u);
	BOOST_CHECK(second.data() == first.data() + 1);
	BOOST_CHECK_EQUAL(buffer.DecodeDest().size(), 3u);
}

BOOST_AUTO_TEST_CASE(ReadBuffer_DecodeDestSpansStagedEndToEnd)
{
	ReadBuffer buffer;
	Append(buffer, "abcd");
	buffer.Consume(2);
	buffer.Stage(1);
	BOOST_CHECK_EQUAL(buffer.DecodeDest().size(), 3u);
}

BOOST_AUTO_TEST_CASE(ReadBuffer_PrepareDoesNotCompactWhileStaged)
{
	ReadBuffer buffer;
	const std::string text(ReadBuffer::CAPACITY - 1000, 'x');
	Append(buffer, text);
	buffer.Consume(500);
	const std::span<char> staged = buffer.Stage(100);
	std::memset(staged.data(), 'S', staged.size());
	BOOST_CHECK_EQUAL(buffer.Prepare().size(), 1000u);
	BOOST_CHECK(Pending(buffer) == std::string_view(text).substr(500));
	BOOST_CHECK(std::string_view(staged.data(), staged.size()) == std::string(100, 'S'));
}

BOOST_AUTO_TEST_CASE(ReadBuffer_CompactsOnlyWhenStagedIsReleased)
{
	ReadBuffer buffer;
	const std::string text(ReadBuffer::CAPACITY - 1000, 'x');
	Append(buffer, text);
	buffer.Consume(500);
	buffer.Stage(100);
	buffer.ReleaseStaged();
	BOOST_CHECK_EQUAL(buffer.Prepare().size(), 1500u);
	BOOST_CHECK(Pending(buffer) == std::string_view(text).substr(500));
}

BOOST_AUTO_TEST_CASE(ReadBuffer_DrainedRawKeepsStaged)
{
	ReadBuffer buffer;
	Append(buffer, "abcd");
	buffer.Consume(4);
	buffer.Stage(2);
	BOOST_CHECK_EQUAL(buffer.Prepare().size(), ReadBuffer::CAPACITY - 4);
	BOOST_CHECK_EQUAL(buffer.Pending().size(), 0u);
}

BOOST_AUTO_TEST_CASE(ReadBuffer_StagedFullBufferHasNoSpace)
{
	ReadBuffer buffer;
	buffer.Commit(ReadBuffer::CAPACITY);
	buffer.Consume(ReadBuffer::CAPACITY - 10);
	buffer.Stage(5);
	BOOST_CHECK_EQUAL(buffer.Prepare().size(), 0u);
	BOOST_CHECK_EQUAL(buffer.Pending().size(), 10u);
}

BOOST_AUTO_TEST_CASE(ReadBuffer_ConsumeAdvancesWhenStagedEndsAtBegin)
{
	ReadBuffer buffer;
	Append(buffer, "abcd");
	buffer.Consume(2);
	buffer.Stage(2);
	buffer.Consume(1);
	BOOST_CHECK(Pending(buffer) == "d");
}

BOOST_AUTO_TEST_SUITE_END()
