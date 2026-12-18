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

#include "LeaseRegistry.h"

BOOST_AUTO_TEST_SUITE(LeaseRegistrySuite)

using network::nntp::LeaseRegistry;
using network::nntp::Running;

namespace
{

// Returns before the end of the frame: the guard must still erase the key.
bool LeaveEarly(std::mutex& mutex, LeaseRegistry& registry, LeaseRegistry::Key key)
{
	LeaseRegistry::Scoped scoped{mutex, registry, key};
	return false;
}

} // namespace

BOOST_AUTO_TEST_CASE(LeaseRegistry_ScopedKeepsKeyUntilFrameEnds)
{
	std::mutex mutex;
	LeaseRegistry registry;
	boost::asio::cancellation_signal signal;
	registry.Add(&signal, Running{});
	{
		LeaseRegistry::Scoped scoped{mutex, registry, &signal};
		BOOST_CHECK(!registry.Empty());
	}
	BOOST_CHECK(registry.Empty());
}

BOOST_AUTO_TEST_CASE(LeaseRegistry_ScopedErasesKeyOnEarlyReturn)
{
	std::mutex mutex;
	LeaseRegistry registry;
	boost::asio::cancellation_signal signal;
	registry.Add(&signal, Running{});
	BOOST_CHECK(!LeaveEarly(mutex, registry, &signal));
	BOOST_CHECK(registry.Empty());
}

BOOST_AUTO_TEST_SUITE_END()
