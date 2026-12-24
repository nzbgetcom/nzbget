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

#ifndef NETWORK_NNTP_SESSION_START_SPACING_H
#define NETWORK_NNTP_SESSION_START_SPACING_H

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <unordered_map>

namespace network::nntp
{

/// Keeps consecutive session starts to one server at least `interval` apart. RFC 8305 §5 spaces connection attempts
/// by the Connection Attempt Delay and recommends 100 ms as the minimum; this applies the same spacing to sessions,
/// which RFC 8305 does not cover. Zero disables it. The clock is the caller's, in milliseconds.
class SessionStartSpacing
{
public:
	static constexpr auto MIN_INTERVAL = std::chrono::milliseconds{100};
	static constexpr auto MAX_INTERVAL = std::chrono::milliseconds{2000};

	explicit SessionStartSpacing(std::chrono::milliseconds interval) noexcept
		: m_interval(interval.count() == 0 ? 0 : std::clamp(interval, MIN_INTERVAL, MAX_INTERVAL).count())
	{
	}

	/// Milliseconds until a session may start to the server; zero when it may start at nowMs.
	int64_t WaitMs(int serverId, int64_t nowMs) const
	{
		const auto it = m_nextStart.find(serverId);
		return it == m_nextStart.end() ? 0 : std::max<int64_t>(it->second - nowMs, 0);
	}

	/// A session starts to the server at nowMs; the next one may follow after the interval.
	void Started(int serverId, int64_t nowMs) { m_nextStart[serverId] = nowMs + m_interval; }

private:
	int64_t m_interval;
	std::unordered_map<int, int64_t> m_nextStart;
};

} // namespace network::nntp

#endif // NETWORK_NNTP_SESSION_START_SPACING_H
