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

#ifndef NETWORK_NNTP_IDLE_POOL_H
#define NETWORK_NNTP_IDLE_POOL_H

#include <chrono>
#include <functional>
#include <map>
#include <optional>
#include <vector>

#include "NntpSlot.h"

namespace network::nntp
{

/// Open sessions kept between articles, per server. Not thread-safe: the owner calls it on its control executor, and
/// the owner's mutex is held around the calls that also read the owner's state.
class IdlePool
{
public:
	struct Expired
	{
		int serverId;
		NntpSlot slot;
	};

	/// Parks a session of the server; its idle time starts at now.
	void Park(int serverId, NntpSlot slot, std::chrono::steady_clock::time_point now);
	/// Takes the session parked last for the server, if any.
	std::optional<NntpSlot> TakeNewest(int serverId);
	size_t Count(int serverId) const;
	/// Removes the sessions idle for at least hold. nextDue becomes the earliest expiry among the ones left, if any.
	std::vector<Expired> ExtractExpired(std::chrono::steady_clock::time_point now, std::chrono::milliseconds hold,
										std::optional<std::chrono::steady_clock::time_point>& nextDue);
	/// Removes, per server, the oldest sessions beyond keepOf(serverId).
	std::vector<Expired> TrimOldest(const std::function<size_t(int)>& keepOf);
	/// Removes every session of every server.
	std::vector<NntpSlot> DrainAll();

private:
	size_t Total() const;
	std::map<int, std::vector<NntpSlot>> m_idle;
};

} // namespace network::nntp

#endif // NETWORK_NNTP_IDLE_POOL_H
