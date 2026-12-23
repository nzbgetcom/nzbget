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

#ifndef NETWORK_NNTP_REFUSAL_POLICY_H
#define NETWORK_NNTP_REFUSAL_POLICY_H

#include <chrono>
#include <map>
#include <optional>
#include <span>
#include <vector>

namespace network::nntp
{

/// Pins a server after two refusals of one kind of request: for PIN_TIME, or until Reset when untimed. One refusal can be a transient 500, so it
/// pins nothing. It has no lock of its own: every call is made under the component's mutex. It works on server ids
/// only, so it does not depend on the server configuration.
class RefusalPolicy final
{
public:
	using Clock = std::chrono::steady_clock;

	/// How long a pin lasts, and how close two refusals must be to count as a pair.
	static constexpr Clock::duration PIN_TIME = std::chrono::minutes(15);

	/// Forgets every refusal and pin for each listed server.
	void Reset(std::span<const int> serverIds);
	bool Pinned(int serverId, Clock::time_point now) const;
	/// Counts one refused request. True when it pins the server: the second refusal within PIN_TIME of the first.
	/// A timed pin lasts PIN_TIME; an untimed one lasts until Reset.
	bool Refuse(int serverId, Clock::time_point now, bool timed);
	/// A request of the server got a usable answer: the next refusal starts again from one.
	void Accept(int serverId);
	/// The servers whose pin ended by now. Each is reported once.
	std::vector<int> TakeLapsed(Clock::time_point now);
	/// When the earliest active pin ends, if any is active.
	std::optional<Clock::time_point> NextExpiry() const;

private:
	struct Server
	{
		Clock::time_point lastRefusal{};
		std::optional<Clock::time_point> pinnedUntil;
		int refusals{0};
	};

	std::map<int, Server> m_servers;
};

} // namespace network::nntp

#endif // NETWORK_NNTP_REFUSAL_POLICY_H
