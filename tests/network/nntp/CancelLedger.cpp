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

#include <cstdint>

#include "CancelLedger.h"

using namespace network::nntp;

BOOST_AUTO_TEST_SUITE(NetworkTest)

BOOST_AUTO_TEST_CASE(CancelLedger_CoversOnlyJobsSubmittedBeforeTheCancel)
{
	CancelLedger ledger;
	const uint64_t before = ledger.NextPosition();
	const int64_t files[] = {7};
	ledger.Record(files);
	const uint64_t after = ledger.NextPosition();

	BOOST_CHECK(ledger.Covers(7, before));
	BOOST_CHECK(!ledger.Covers(7, after));
	BOOST_CHECK(!ledger.Covers(8, before));

	ledger.Forget(7);
	BOOST_CHECK(!ledger.Covers(7, before));
}

BOOST_AUTO_TEST_SUITE_END()
