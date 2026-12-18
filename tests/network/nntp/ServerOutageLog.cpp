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

#include "ServerOutageLog.h"

BOOST_AUTO_TEST_SUITE(ServerOutageLogSuite)

using network::Error;
using network::nntp::ServerOutageLog;
using Clock = ServerOutageLog::Clock;

BOOST_AUTO_TEST_CASE(ServerOutageLog_EachErrorKindIsReportedOncePerOutage)
{
	ServerOutageLog log;
	const auto t0 = Clock::time_point{};

	BOOST_CHECK(log.RecordFailure("Server1", Error::NntpPermissionDenied, t0));
	BOOST_CHECK(!log.RecordFailure("Server1", Error::NntpPermissionDenied, t0 + std::chrono::seconds(5)));
	// A different failure is a change of cause and must not be hidden behind the first one.
	BOOST_CHECK(log.RecordFailure("Server1", Error::ConnectFailed, t0 + std::chrono::seconds(10)));
	BOOST_CHECK(!log.RecordFailure("Server1", Error::ConnectFailed, t0 + std::chrono::seconds(15)));
	// Flapping between known causes is not reported again.
	BOOST_CHECK(!log.RecordFailure("Server1", Error::NntpPermissionDenied, t0 + std::chrono::seconds(20)));
}

BOOST_AUTO_TEST_CASE(ServerOutageLog_CancelDoesNotStartOrChangeAnOutage)
{
	ServerOutageLog log;
	const auto t0 = Clock::time_point{};

	BOOST_CHECK(!log.RecordFailure("Server1", Error::Canceled, t0));
	BOOST_CHECK(!log.RecordSuccess("Server1", t0).has_value());

	log.RecordFailure("Server1", Error::Timeout, t0);
	BOOST_CHECK(!log.RecordFailure("Server1", Error::Canceled, t0 + std::chrono::seconds(1)));
	const auto ended = log.RecordSuccess("Server1", t0 + std::chrono::seconds(2));
	BOOST_REQUIRE(ended.has_value());
	BOOST_CHECK_EQUAL(ended->failures, 1);
}

BOOST_AUTO_TEST_CASE(ServerOutageLog_SuccessEndsOutageWithLengthAndCount)
{
	ServerOutageLog log;
	const auto t0 = Clock::time_point{};
	log.RecordFailure("Server1", Error::Timeout, t0);
	log.RecordFailure("Server1", Error::ResolveFailed, t0 + std::chrono::seconds(10));

	const auto ended = log.RecordSuccess("Server1", t0 + std::chrono::seconds(30));

	BOOST_REQUIRE(ended.has_value());
	BOOST_CHECK(ended->length == std::chrono::seconds(30));
	BOOST_CHECK_EQUAL(ended->failures, 2);
}

BOOST_AUTO_TEST_CASE(ServerOutageLog_SuccessWithoutOutageIsSilent)
{
	ServerOutageLog log;
	BOOST_CHECK(!log.RecordSuccess("Server1", Clock::time_point{}).has_value());
}

BOOST_AUTO_TEST_CASE(ServerOutageLog_NewOutageStartsAfterRecovery)
{
	ServerOutageLog log;
	const auto t0 = Clock::time_point{};
	log.RecordFailure("Server1", Error::Timeout, t0);
	log.RecordSuccess("Server1", t0 + std::chrono::seconds(1));

	BOOST_CHECK(log.RecordFailure("Server1", Error::Timeout, t0 + std::chrono::seconds(2)));
}

BOOST_AUTO_TEST_CASE(ServerOutageLog_ServersAreTrackedIndependently)
{
	ServerOutageLog log;
	const auto t0 = Clock::time_point{};
	log.RecordFailure("Server1", Error::Timeout, t0);

	BOOST_CHECK(log.RecordFailure("Server2", Error::Timeout, t0));
	const auto server2 = log.RecordSuccess("Server2", t0);
	BOOST_REQUIRE(server2.has_value());
	BOOST_CHECK_EQUAL(server2->failures, 1);
	BOOST_CHECK(log.RecordSuccess("Server1", t0).has_value());
}

BOOST_AUTO_TEST_SUITE_END()
