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
#include "BinRpcValidate.h"

BOOST_AUTO_TEST_SUITE(RemoteTest)

BOOST_AUTO_TEST_CASE(BinRpcTrailingLenRejectsZeroNegativeAndOverCap)
{
	BOOST_CHECK(binrpcvalidate::ValidTrailingLen(1, binrpcvalidate::MAX_LOG_TEXT_LEN));
	BOOST_CHECK(binrpcvalidate::ValidTrailingLen(binrpcvalidate::MAX_LOG_TEXT_LEN, binrpcvalidate::MAX_LOG_TEXT_LEN));
	BOOST_CHECK(!binrpcvalidate::ValidTrailingLen(0, binrpcvalidate::MAX_LOG_TEXT_LEN));
	BOOST_CHECK(!binrpcvalidate::ValidTrailingLen(-1, binrpcvalidate::MAX_LOG_TEXT_LEN));
	BOOST_CHECK(!binrpcvalidate::ValidTrailingLen(INT32_MIN, binrpcvalidate::MAX_NZB_LEN));
	BOOST_CHECK(!binrpcvalidate::ValidTrailingLen(binrpcvalidate::MAX_LOG_TEXT_LEN + 1, binrpcvalidate::MAX_LOG_TEXT_LEN));
	BOOST_CHECK(binrpcvalidate::ValidTrailingLen(binrpcvalidate::MAX_NZB_LEN, binrpcvalidate::MAX_NZB_LEN));
	BOOST_CHECK(!binrpcvalidate::ValidTrailingLen(binrpcvalidate::MAX_NZB_LEN + 1, binrpcvalidate::MAX_NZB_LEN));
	BOOST_CHECK(!binrpcvalidate::ValidTrailingLen(INT32_MAX, binrpcvalidate::MAX_NZB_LEN));
}

BOOST_AUTO_TEST_CASE(BinRpcEditLayoutAcceptsClientShapes)
{
	// text "abc" padded to 4, two ids, names "a" and "bc" padded to 8
	BOOST_CHECK(binrpcvalidate::ValidEditQueueLayout(2, 2, 8, 4, 20));
	// ids only
	BOOST_CHECK(binrpcvalidate::ValidEditQueueLayout(1, 0, 0, 0, 4));
	// names only
	BOOST_CHECK(binrpcvalidate::ValidEditQueueLayout(0, 1, 4, 0, 4));
}

BOOST_AUTO_TEST_CASE(BinRpcEditLayoutRejectsAttackShapes)
{
	// negative textLen cancelling positive ids (the underflow shape)
	BOOST_CHECK(!binrpcvalidate::ValidEditQueueLayout(25, 0, 0, -100, 0));
	BOOST_CHECK(!binrpcvalidate::ValidEditQueueLayout(25, 0, 0, -100, 100));
	// ids requested with an empty buffer
	BOOST_CHECK(!binrpcvalidate::ValidEditQueueLayout(1, 0, 0, 0, 0));
	// negative counts and lengths
	BOOST_CHECK(!binrpcvalidate::ValidEditQueueLayout(-1, 0, 0, 0, 0));
	BOOST_CHECK(!binrpcvalidate::ValidEditQueueLayout(0, -1, 0, 0, 0));
	BOOST_CHECK(!binrpcvalidate::ValidEditQueueLayout(0, 0, -4, 0, -4));
	// sum mismatch
	BOOST_CHECK(!binrpcvalidate::ValidEditQueueLayout(1, 0, 0, 0, 8));
	// buffer above the cap, sum otherwise consistent
	BOOST_CHECK(!binrpcvalidate::ValidEditQueueLayout(0, 0, binrpcvalidate::MAX_EDIT_QUEUE_LEN + 1, 0, binrpcvalidate::MAX_EDIT_QUEUE_LEN + 1));
	BOOST_CHECK(binrpcvalidate::ValidEditQueueLayout(0, 0, binrpcvalidate::MAX_EDIT_QUEUE_LEN, 0, binrpcvalidate::MAX_EDIT_QUEUE_LEN));
}

BOOST_AUTO_TEST_CASE(BinRpcNamesTerminated)
{
	const char padded[] = "a\0bc\0\x11\x22\x33";
	BOOST_CHECK(binrpcvalidate::NamesTerminated(padded, 8, 2));

	const char noNul[4] = { 'a', 'b', 'c', 'd' };
	BOOST_CHECK(!binrpcvalidate::NamesTerminated(noNul, 4, 1));

	const char oneName[] = "a";
	BOOST_CHECK(!binrpcvalidate::NamesTerminated(oneName, 2, 2));

	BOOST_CHECK(!binrpcvalidate::NamesTerminated(nullptr, 0, 1));
	BOOST_CHECK(binrpcvalidate::NamesTerminated(nullptr, 0, 0));
}

BOOST_AUTO_TEST_CASE(BinRpcTextTerminated)
{
	const char padded[] = "abc";
	BOOST_CHECK(binrpcvalidate::TextTerminated(padded, 4));

	const char noNul[4] = { 'a', 'b', 'c', 'd' };
	BOOST_CHECK(!binrpcvalidate::TextTerminated(noNul, 4));

	BOOST_CHECK(binrpcvalidate::TextTerminated(nullptr, 0));
}

BOOST_AUTO_TEST_SUITE_END()
