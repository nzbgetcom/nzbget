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
#include <string>
#include <vector>

#include "Handshake.h"

using namespace network;
using namespace network::nntp;

namespace
{

Handshake::Step Feed(Handshake& handshake, std::string_view line)
{
	auto status = ParseStatusLine(line);
	BOOST_REQUIRE(status);
	return handshake.OnReply(*status);
}

} // namespace

BOOST_AUTO_TEST_SUITE(HandshakeSuite)

BOOST_AUTO_TEST_CASE(Handshake_AuthorizesWithUserAndPassword)
{
	Handshake handshake("user", "pass");

	auto step = Feed(handshake, "200 ready");
	BOOST_CHECK(step.type == Handshake::Type::Send);
	BOOST_CHECK_EQUAL(step.command, "AUTHINFO USER ");
	BOOST_CHECK_EQUAL(step.argument, "user");

	step = Feed(handshake, "381 password required");
	BOOST_CHECK(step.type == Handshake::Type::Send);
	BOOST_CHECK_EQUAL(step.command, "AUTHINFO PASS ");
	BOOST_CHECK_EQUAL(step.argument, "pass");

	step = Feed(handshake, "281 welcome");
	BOOST_CHECK(step.type == Handshake::Type::Done);
}

BOOST_AUTO_TEST_CASE(Handshake_AcceptsWithoutPassword)
{
	Handshake handshake("user", "pass");

	auto step = Feed(handshake, "200 ready");
	BOOST_CHECK(step.type == Handshake::Type::Send);
	step = Feed(handshake, "281 welcome");
	BOOST_CHECK(step.type == Handshake::Type::Done);
}

BOOST_AUTO_TEST_CASE(Handshake_WithoutCredentialsFinishesAfterGreeting)
{
	Handshake handshake("", "");

	auto step = Feed(handshake, "200 ready");
	BOOST_CHECK(step.type == Handshake::Type::Done);
}

BOOST_AUTO_TEST_CASE(Handshake_RejectsFailedGreeting)
{
	Handshake handshake("user", "pass");

	auto step = Feed(handshake, "400 service temporarily unavailable");
	BOOST_CHECK(step.type == Handshake::Type::Failed);
	BOOST_CHECK_EQUAL(step.reply.code, 400);
	BOOST_CHECK(step.reply.error == Error::NntpServiceUnavailable);
	BOOST_CHECK_EQUAL(step.reply.text, "service temporarily unavailable");
}

BOOST_AUTO_TEST_CASE(Handshake_RejectsBadPassword)
{
	Handshake handshake("user", "bad");

	Feed(handshake, "200 ready");
	Feed(handshake, "381 password required");
	auto step = Feed(handshake, "481 authentication failed");

	BOOST_CHECK(step.type == Handshake::Type::Failed);
	BOOST_CHECK_EQUAL(step.reply.code, 481);
	BOOST_CHECK(step.reply.error == Error::NntpAuthRejected);
}

BOOST_AUTO_TEST_CASE(Handshake_RetriesUserWhenServerAsksAgain)
{
	Handshake handshake("user", "pass");

	Feed(handshake, "200 ready");
	auto step = Feed(handshake, "480 authentication required");
	BOOST_CHECK(step.type == Handshake::Type::Send);
	BOOST_CHECK_EQUAL(step.command, "AUTHINFO USER ");

	step = Feed(handshake, "381 password required");
	BOOST_CHECK_EQUAL(step.command, "AUTHINFO PASS ");
	step = Feed(handshake, "281 welcome");
	BOOST_CHECK(step.type == Handshake::Type::Done);
}

BOOST_AUTO_TEST_CASE(Handshake_RetriesPasswordWhenServerAsksAgain)
{
	Handshake handshake("user", "pass");

	Feed(handshake, "200 ready");
	Feed(handshake, "381 password required");
	auto step = Feed(handshake, "381 password required");
	BOOST_CHECK(step.type == Handshake::Type::Send);
	BOOST_CHECK_EQUAL(step.command, "AUTHINFO PASS ");

	step = Feed(handshake, "281 welcome");
	BOOST_CHECK(step.type == Handshake::Type::Done);
}

BOOST_AUTO_TEST_CASE(Handshake_StopsAfterRetryLimit)
{
	Handshake handshake("user", "pass");
	Feed(handshake, "200 ready");

	for (int i = 0; i < 10; ++i)
	{
		BOOST_REQUIRE(Feed(handshake, "480 authentication required").type == Handshake::Type::Send);
	}
	auto step = Feed(handshake, "480 authentication required");
	BOOST_CHECK(step.type == Handshake::Type::Failed);
	BOOST_CHECK(step.reply.error == Error::NntpAuthRequired);
}

BOOST_AUTO_TEST_CASE(Handshake_FailedStepAlwaysCarriesAnError)
{
	// 1xx greeting: not a success, and the code table maps it to no error.
	Handshake greeting("user", "pass");
	auto step = Feed(greeting, "100 help text");
	BOOST_CHECK(step.type == Handshake::Type::Failed);
	BOOST_CHECK(step.reply.error == Error::NntpUnexpectedResponse);

	// 2xx other than 281 does not complete the authorization.
	Handshake user("user", "pass");
	Feed(user, "200 ready");
	step = Feed(user, "250 ok");
	BOOST_CHECK(step.type == Handshake::Type::Failed);
	BOOST_CHECK(step.reply.error == Error::NntpUnexpectedResponse);

	// Repeated password prompts beyond the limit must not end with an empty error.
	Handshake password("user", "pass");
	Feed(password, "200 ready");
	Feed(password, "381 password required");
	for (int i = 0; i < 10; ++i)
	{
		BOOST_REQUIRE(Feed(password, "381 password required").type == Handshake::Type::Send);
	}
	step = Feed(password, "381 password required");
	BOOST_CHECK(step.type == Handshake::Type::Failed);
	BOOST_CHECK(step.reply.error == Error::NntpUnexpectedResponse);
}

BOOST_AUTO_TEST_CASE(Handshake_SendsOnlyCredentials)
{
	Handshake handshake("user", "pass");
	std::vector<std::string> commands;

	auto step = Feed(handshake, "200 ready");
	while (step.type == Handshake::Type::Send)
	{
		commands.emplace_back(step.command);
		step = Feed(handshake, commands.size() == 1 ? "381 password required" : "281 welcome");
	}
	BOOST_CHECK(step.type == Handshake::Type::Done);
	BOOST_REQUIRE_EQUAL(commands.size(), 2);
	for (const std::string& command : commands)
	{
		BOOST_CHECK_EQUAL(command.rfind("AUTHINFO ", 0), 0);
	}
}

BOOST_AUTO_TEST_SUITE_END()
