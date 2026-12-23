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

#ifndef NETWORK_NNTP_SLOT_H
#define NETWORK_NNTP_SLOT_H

#include <chrono>
#include <memory>

#include "Async.h"
#include "ConnectionSlot.h"

namespace network::nntp
{

/// A connection the component owns, the executor it runs on, and when it went idle.
struct NntpSlot
{
	std::unique_ptr<ConnectionSlot> connection;
	async::Executor executor;						   // the connection is used only on this executor
	std::chrono::steady_clock::time_point idleSince{}; // set when the slot is parked in the idle pool
};

} // namespace network::nntp

#endif // NETWORK_NNTP_SLOT_H
