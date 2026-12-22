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

#include "daemon/network/WinnerBook.h"

using namespace std::chrono_literals;

BOOST_AUTO_TEST_SUITE(NetworkTest)

namespace
{

using network::IPVersion;
using network::tcp;
using Book = network::WinnerBook;
using Clock = Book::Clock;

tcp::endpoint Ep(uint16_t port)
{
	return tcp::endpoint(boost::asio::ip::make_address("127.0.0.1"), port);
}

}

BOOST_AUTO_TEST_CASE(WinnerBook_RecordedWinnerIsKnownUntilTtl)
{
	Book book;
	const auto t0 = Clock::now();
	book.RecordWinner("news", 119, IPVersion::V4, Ep(1), t0);

	const auto known = book.Find("news", 119, IPVersion::V4, t0 + 59s);
	BOOST_REQUIRE(known.has_value());
	BOOST_CHECK(known->winner == Ep(1));
	BOOST_CHECK(!book.Find("news", 119, IPVersion::V4, t0 + 60s).has_value());
}

BOOST_AUTO_TEST_CASE(WinnerBook_OneProbeInFlightPerKey)
{
	Book book;
	const auto t0 = Clock::now();

	const auto token = book.BeginProbe("news", 119, IPVersion::V4, t0, Book::FLIGHT_EXPIRY);
	BOOST_REQUIRE(token.has_value());
	BOOST_CHECK(!book.BeginProbe("news", 119, IPVersion::V4, t0 + 1s, Book::FLIGHT_EXPIRY).has_value());

	BOOST_CHECK(book.EndProbe("news", 119, IPVersion::V4, *token));
	BOOST_CHECK(book.BeginProbe("news", 119, IPVersion::V4, t0 + 2s, Book::FLIGHT_EXPIRY).has_value());
}

BOOST_AUTO_TEST_CASE(WinnerBook_NoProbeWhileWinnerIsKnown)
{
	Book book;
	const auto t0 = Clock::now();
	book.RecordWinner("news", 119, IPVersion::V4, Ep(1), t0);

	BOOST_CHECK(!book.BeginProbe("news", 119, IPVersion::V4, t0 + 1s, Book::FLIGHT_EXPIRY).has_value());
}

BOOST_AUTO_TEST_CASE(WinnerBook_RecordingWinnerEndsFlight)
{
	Book book;
	const auto t0 = Clock::now();
	const auto token = book.BeginProbe("news", 119, IPVersion::V4, t0, Book::FLIGHT_EXPIRY);
	BOOST_REQUIRE(token.has_value());

	const auto generation = book.RecordWinner("news", 119, IPVersion::V4, Ep(1), t0 + 1s, *token);
	BOOST_REQUIRE_NE(generation, 0u);
	// Without the winner, the flight must be over: a probe is allowed at once (the flight would last until t0 + 30 s).
	book.Invalidate("news", 119, IPVersion::V4, generation);

	BOOST_CHECK(book.BeginProbe("news", 119, IPVersion::V4, t0 + 2s, Book::FLIGHT_EXPIRY).has_value());
}

// A recorded winner blocks probes until its TTL ends, without any flight involved.
BOOST_AUTO_TEST_CASE(WinnerBook_RecordedWinnerBlocksProbeUntilTtl)
{
	Book book;
	const auto t0 = Clock::now();
	book.RecordWinner("news", 119, IPVersion::V4, Ep(1), t0 + 1s);

	BOOST_CHECK(!book.BeginProbe("news", 119, IPVersion::V4, t0 + 2s, Book::FLIGHT_EXPIRY).has_value());
	// The winner was recorded at t0 + 1 s, so its TTL ends at t0 + 61 s.
	BOOST_CHECK(book.BeginProbe("news", 119, IPVersion::V4, t0 + 61s, Book::FLIGHT_EXPIRY).has_value());
}

// A probe whose owner vanished must not block the host for good: the flight expires as a backstop.
BOOST_AUTO_TEST_CASE(WinnerBook_FlightExpiresAsBackstop)
{
	Book book;
	const auto t0 = Clock::now();
	BOOST_REQUIRE(book.BeginProbe("news", 119, IPVersion::V4, t0, Book::FLIGHT_EXPIRY));

	BOOST_CHECK(!book.BeginProbe("news", 119, IPVersion::V4, t0 + 29s, Book::FLIGHT_EXPIRY).has_value());
	BOOST_CHECK(book.BeginProbe("news", 119, IPVersion::V4, t0 + 30s, Book::FLIGHT_EXPIRY).has_value());
}

// The caller may give a flight a longer expiry than the default and read its absolute deadline back.
BOOST_AUTO_TEST_CASE(WinnerBook_BeginProbeUsesGivenExpiryAndFlightUntil)
{
	Book book;
	const auto t0 = Clock::now();
	BOOST_REQUIRE(book.BeginProbe("news", 119, IPVersion::V4, t0, 45s));

	const auto until = book.FlightUntil("news", 119, IPVersion::V4, t0 + 1s);
	BOOST_REQUIRE(until.has_value());
	BOOST_CHECK(*until == t0 + 45s);
	BOOST_CHECK(!book.FlightUntil("news", 119, IPVersion::V4, t0 + 45s).has_value());
	BOOST_CHECK(!book.BeginProbe("news", 119, IPVersion::V4, t0 + 44s, Book::FLIGHT_EXPIRY).has_value());
	BOOST_CHECK(book.BeginProbe("news", 119, IPVersion::V4, t0 + 45s, Book::FLIGHT_EXPIRY).has_value());
}

// A probe that outlived its flight must not end the newer flight that replaced it.
BOOST_AUTO_TEST_CASE(WinnerBook_StaleEndProbeLeavesNewerFlightAlone)
{
	Book book;
	const auto t0 = Clock::now();
	const auto first = book.BeginProbe("news", 119, IPVersion::V4, t0, Book::FLIGHT_EXPIRY);
	BOOST_REQUIRE(first.has_value());
	const auto second = book.BeginProbe("news", 119, IPVersion::V4, t0 + 30s, Book::FLIGHT_EXPIRY);
	BOOST_REQUIRE(second.has_value());

	BOOST_CHECK(!book.EndProbe("news", 119, IPVersion::V4, *first));
	const auto until = book.FlightUntil("news", 119, IPVersion::V4, t0 + 31s);
	BOOST_REQUIRE(until.has_value());
	BOOST_CHECK(*until == t0 + 60s);
	BOOST_CHECK(book.EndProbe("news", 119, IPVersion::V4, *second));
}

// A probe that outlived its flight must not record a winner over the newer flight's outcome.
BOOST_AUTO_TEST_CASE(WinnerBook_StaleRecordWinnerIsIgnored)
{
	Book book;
	const auto t0 = Clock::now();
	const auto first = book.BeginProbe("news", 119, IPVersion::V4, t0, Book::FLIGHT_EXPIRY);
	BOOST_REQUIRE(first.has_value());
	const auto second = book.BeginProbe("news", 119, IPVersion::V4, t0 + 30s, Book::FLIGHT_EXPIRY);
	BOOST_REQUIRE(second.has_value());

	BOOST_CHECK_EQUAL(book.RecordWinner("news", 119, IPVersion::V4, Ep(1), t0 + 31s, *first), 0u);
	BOOST_CHECK(!book.Find("news", 119, IPVersion::V4, t0 + 31s).has_value());
	BOOST_CHECK(book.RecordWinner("news", 119, IPVersion::V4, Ep(2), t0 + 32s, *second) != 0u);
	const auto known = book.Find("news", 119, IPVersion::V4, t0 + 33s);
	BOOST_REQUIRE(known.has_value());
	BOOST_CHECK(known->winner == Ep(2));
}

BOOST_AUTO_TEST_CASE(WinnerBook_InvalidateWithCurrentGenerationForgetsWinner)
{
	Book book;
	const auto t0 = Clock::now();
	const auto generation = book.RecordWinner("news", 119, IPVersion::V4, Ep(1), t0);

	book.Invalidate("news", 119, IPVersion::V4, generation);

	BOOST_CHECK(!book.Find("news", 119, IPVersion::V4, t0).has_value());
}

// A failed dial to an older winner must not forget the newer one that replaced it.
BOOST_AUTO_TEST_CASE(WinnerBook_InvalidateWithStaleGenerationIsIgnored)
{
	Book book;
	const auto t0 = Clock::now();
	const auto stale = book.RecordWinner("news", 119, IPVersion::V4, Ep(1), t0);
	book.RecordWinner("news", 119, IPVersion::V4, Ep(2), t0 + 1s);

	book.Invalidate("news", 119, IPVersion::V4, stale);

	const auto known = book.Find("news", 119, IPVersion::V4, t0 + 2s);
	BOOST_REQUIRE(known.has_value());
	BOOST_CHECK(known->winner == Ep(2));
}

BOOST_AUTO_TEST_CASE(WinnerBook_IpVersionAndPortArePartOfKey)
{
	Book book;
	const auto t0 = Clock::now();
	book.RecordWinner("news", 119, IPVersion::V4, Ep(1), t0);

	BOOST_CHECK(!book.Find("news", 119, IPVersion::V6, t0).has_value());
	BOOST_CHECK(!book.Find("news", 563, IPVersion::V4, t0).has_value());
}

// A key with a live flight is never evicted, even when it has no winner and would otherwise go first.
BOOST_AUTO_TEST_CASE(WinnerBook_EvictionSkipsKeyWithLiveFlight)
{
	Book book;
	const auto t0 = Clock::now() + Book::FLIGHT_EXPIRY;
	BOOST_REQUIRE(book.BeginProbe("host0", 119, IPVersion::V4, t0, Book::FLIGHT_EXPIRY));
	// All at t0, inside the flight: after 30 s the flight would expire and the test would prove nothing.
	for (int i = 1; i <= 64; ++i)
	{
		book.RecordWinner("host" + std::to_string(i), 119, IPVersion::V4, Ep(1), t0);
	}

	// Still in flight: a second probe is refused. If host0 had been evicted, this would be a new probe.
	BOOST_CHECK(!book.BeginProbe("host0", 119, IPVersion::V4, t0 + 1s, Book::FLIGHT_EXPIRY).has_value());
}

// The 65th host evicts the oldest entry; the cache never holds more than 64 keys.
BOOST_AUTO_TEST_CASE(WinnerBook_EvictsOldestAtSixtyFourKeys)
{
	Book book;
	const auto t0 = Clock::now();
	for (int i = 0; i <= 64; ++i)
	{
		book.RecordWinner("host" + std::to_string(i), 119, IPVersion::V4, Ep(1), t0 + std::chrono::seconds{i});
	}

	// host0 is still inside its TTL here, so its absence can only be eviction.
	const auto now = t0 + 59s;
	BOOST_CHECK(!book.Find("host0", 119, IPVersion::V4, now).has_value());
	BOOST_CHECK(book.Find("host1", 119, IPVersion::V4, now).has_value());
	BOOST_CHECK(book.Find("host64", 119, IPVersion::V4, now).has_value());
}

BOOST_AUTO_TEST_SUITE_END()
