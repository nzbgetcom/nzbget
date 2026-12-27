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

#include "ConnectionValidator.h"
#include "Options.h"

BOOST_AUTO_TEST_SUITE(SystemHealthTest)
BOOST_AUTO_TEST_SUITE(ConnectionValidatorsSuite)

BOOST_AUTO_TEST_CASE(TestUrlProxyValidators)
{
	// Empty host disables validation even if port is out of range
	{
		Options::CmdOptList cmdOpts;
		cmdOpts.push_back("UrlProxyHost=");
		cmdOpts.push_back("UrlProxyPort=0");
		Options options(&cmdOpts, nullptr);

		BOOST_CHECK(SystemHealth::Connection::UrlProxyHostValidator(options).Validate().IsOk());
		BOOST_CHECK(SystemHealth::Connection::UrlProxyPortValidator(options).Validate().IsOk());
	}

	// Valid host + valid port
	{
		Options::CmdOptList cmdOpts;
		cmdOpts.push_back("UrlProxyHost=192.168.0.94");
		cmdOpts.push_back("UrlProxyPort=8118");
		Options options(&cmdOpts, nullptr);

		BOOST_CHECK(SystemHealth::Connection::UrlProxyHostValidator(options).Validate().IsOk());
		BOOST_CHECK(SystemHealth::Connection::UrlProxyPortValidator(options).Validate().IsOk());
	}

	// Invalid port when host is set
	{
		Options::CmdOptList cmdOpts;
		cmdOpts.push_back("UrlProxyHost=proxy.local");
		cmdOpts.push_back("UrlProxyPort=70000");
		Options options(&cmdOpts, nullptr);

		BOOST_CHECK(SystemHealth::Connection::UrlProxyHostValidator(options).Validate().IsOk());
		BOOST_CHECK(SystemHealth::Connection::UrlProxyPortValidator(options).Validate().IsError());
	}

	// Invalid host when non-empty
	{
		Options::CmdOptList cmdOpts;
		cmdOpts.push_back("UrlProxyHost=bad host!");
		cmdOpts.push_back("UrlProxyPort=8080");
		Options options(&cmdOpts, nullptr);

		BOOST_CHECK(SystemHealth::Connection::UrlProxyHostValidator(options).Validate().IsError());
		BOOST_CHECK(SystemHealth::Connection::UrlProxyPortValidator(options).Validate().IsOk());
	}
}

BOOST_AUTO_TEST_SUITE_END()
BOOST_AUTO_TEST_SUITE_END()
