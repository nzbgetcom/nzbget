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

#include "StatusLine.h"
#include <boost/test/unit_test.hpp>

BOOST_AUTO_TEST_SUITE(NetworkTest)

using namespace network;
using namespace network::nntp;

BOOST_AUTO_TEST_CASE(StatusLine_ParsesCodeAndText)
{
	auto status = ParseStatusLine("222 0 <a@b> body follows");
	BOOST_REQUIRE(status);
	BOOST_CHECK_EQUAL(status->code, 222);
	BOOST_CHECK_EQUAL(status->text, "0 <a@b> body follows");
}

BOOST_AUTO_TEST_CASE(StatusLine_CodeWithoutText)
{
	auto status = ParseStatusLine("200");
	BOOST_REQUIRE(status);
	BOOST_CHECK_EQUAL(status->code, 200);
	BOOST_CHECK(status->text.empty());
}

BOOST_AUTO_TEST_CASE(StatusLine_RejectsMalformed)
{
	BOOST_CHECK(!ParseStatusLine(""));
	BOOST_CHECK(!ParseStatusLine("20"));
	BOOST_CHECK(!ParseStatusLine("2x0 text"));
	BOOST_CHECK(!ParseStatusLine("200text"));
}

BOOST_AUTO_TEST_CASE(StatusLine_MessageIdEchoMatchesOctetsAndIgnoresBrackets)
{
	BOOST_CHECK(MatchesEchoedMessageId("0 <abc@host> body", "<abc@host>"));
	BOOST_CHECK(MatchesEchoedMessageId("0 abc@host body", "<abc@host>"));
}

BOOST_AUTO_TEST_CASE(StatusLine_MessageIdEchoMismatchIsRejected)
{
	BOOST_CHECK(!MatchesEchoedMessageId("0 <other@host> body", "<abc@host>"));
	BOOST_CHECK(!MatchesEchoedMessageId("0 <abc@hostx> body", "<abc@host>"));
}

BOOST_AUTO_TEST_CASE(StatusLine_AbsentEchoMatches)
{
	BOOST_CHECK(MatchesEchoedMessageId("no such article", "<abc@host>"));
}

BOOST_AUTO_TEST_CASE(StatusLine_HighBytesCompareExactly)
{
	BOOST_CHECK(MatchesEchoedMessageId("0 <\xC9\xE9@x> body", "<\xC9\xE9@x>"));
	BOOST_CHECK(!MatchesEchoedMessageId("0 <\xC9@x> body", "<\xE9@x>"));
}

BOOST_AUTO_TEST_CASE(StatusLine_MessageIdEchoIsCaseSensitive)
{
	BOOST_CHECK(!MatchesEchoedMessageId("0 <ABC@X>", "<abc@x>"));
	BOOST_CHECK(!MatchesEchoedMessageId("0 <\xC0@x>", "<\xE0@x>"));
}

BOOST_AUTO_TEST_CASE(StatusLine_ParseAcceptsHighBytesInText)
{
	const auto status = ParseStatusLine("222 \xE9\xA0\x80 body");
	BOOST_REQUIRE(status.has_value());
	BOOST_CHECK_EQUAL(status->code, 222);
	BOOST_CHECK(status->text == "\xE9\xA0\x80 body");
	BOOST_CHECK(!ParseStatusLine("\xB2\x30\x30 x").has_value());
}

BOOST_AUTO_TEST_SUITE_END()
