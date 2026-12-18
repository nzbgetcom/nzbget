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

#ifndef NETWORK_NNTP_SERVER_GATE_H
#define NETWORK_NNTP_SERVER_GATE_H

#include <algorithm>
#include <cstdint>
#include <optional>
#include <unordered_map>

namespace network::nntp
{

/// Paces new sessions to a server that refuses them. A server with no failed dial is never paced, so a healthy
/// fleet still dials all its slots at once. After a failed dial the next dial waits retryInterval. Each failure of a
/// new episode doubles the wait, up to 8 x retryInterval. In that state only one dial is in flight at a time: a
/// refused fleet is probed by one slot, not by all of them at the same instant. A successful dial halves the wait,
/// so the fleet ramps back gradually.
///
/// The probe is released by its outcome (DialSucceeded, DialFailed) or by DialAbandoned when its lease ends without
/// one. probeExpiry is only a backstop for a probe that is lost without either. Time is in seconds, passed in, so
/// the rule is testable. Callers serialise access; the dispatcher is used under the component's mutex.
class ServerGate
{
public:
	/// probeExpiry is a backstop: it must exceed the longest a live probe can take (every phase of a dial is bounded
	/// by the server timeout), or a slow but live probe is overtaken by the next one.
	explicit ServerGate(int64_t retryInterval, int64_t probeExpiry = 300)
		: m_retryInterval(retryInterval), m_probeExpiry(probeExpiry)
	{
	}

	/// True when a new session may be dialed to the server now.
	bool MayDial(int serverId, int64_t now) const
	{
		if (m_retryInterval <= 0)
		{
			return true;
		}
		const auto it = m_pace.find(serverId);
		if (it == m_pace.end() || it->second.failures == 0)
		{
			return true;
		}
		return now >= it->second.nextDialAt && now >= it->second.probeUntil;
	}

	/// The moment MayDial turns true for a paced server; empty when the server may be dialed now or is never paced.
	std::optional<int64_t> RetryAt(int serverId, int64_t now) const
	{
		if (MayDial(serverId, now))
		{
			return std::nullopt;
		}
		const auto it = m_pace.find(serverId);
		if (it == m_pace.end())
		{
			return std::nullopt;
		}
		return std::max(it->second.nextDialAt, it->second.probeUntil);
	}

	/// A lease opens a new session to the server. In the paced state this is the one probe in flight.
	void DialStarted(int serverId, int64_t now)
	{
		Pace& pace = m_pace[serverId];
		if (pace.failures == 0)
		{
			return;
		}
		pace.probeUntil = now + m_probeExpiry;
		pace.nextDialAt = now + WaitAfter(pace.failures);
	}

	/// The lease that held the probe ended without a dial outcome (cancelled, stopped, or a new config generation).
	/// The probe is released; the wait already set stays, so the server is not dialed again before it.
	void DialAbandoned(int serverId)
	{
		const auto it = m_pace.find(serverId);
		if (it != m_pace.end())
		{
			it->second.probeUntil = 0;
		}
	}

	/// A dial to the server was refused or timed out. Failures inside the current wait belong to the same episode
	/// and do not escalate it again.
	void DialFailed(int serverId, int64_t now)
	{
		Pace& pace = m_pace[serverId];
		pace.probeUntil = 0;
		if (pace.failures == 0 || now - pace.lastFailureAt >= WaitAfter(pace.failures))
		{
			pace.failures = std::min(pace.failures + 1, MAX_STEPS);
			pace.lastFailureAt = now;
		}
		pace.nextDialAt = now + WaitAfter(pace.failures);
	}

	/// A dial to the server opened a session: the server has room again, so one step of the wait is given back.
	void DialSucceeded(int serverId, int64_t now)
	{
		Pace& pace = m_pace[serverId];
		pace.probeUntil = 0;
		if (pace.failures > 0)
		{
			pace.failures--;
		}
		pace.nextDialAt = now + WaitAfter(pace.failures);
	}

private:
	static constexpr int MAX_STEPS = 4; // waits of 1, 2, 4 and 8 x retryInterval

	struct Pace
	{
		int failures{0};
		int64_t lastFailureAt{0};
		int64_t nextDialAt{0};
		int64_t probeUntil{0}; // while a probe is in flight, nothing else is dialed
	};

	int64_t WaitAfter(int failures) const { return failures == 0 ? 0 : m_retryInterval << (failures - 1); }

	int64_t m_retryInterval;
	int64_t m_probeExpiry;
	std::unordered_map<int, Pace> m_pace;
};

} // namespace network::nntp

#endif
