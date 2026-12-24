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

#ifndef SERVEROUTAGELOG_H
#define SERVEROUTAGELOG_H

#include <chrono>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>

#include "Error.h"

namespace network::nntp
{

// Per server, tells each new cause of an outage from the retries that repeat a known cause, and the
// recovery from the successes that follow it. Connections fail on many threads at once, so the state is locked.
class ServerOutageLog
{
public:
	using Clock = std::chrono::steady_clock;

	struct Ended
	{
		Clock::duration length{};
		int failures{0};
	};

	// True when the failure starts the outage (the server was reachable before) or its cause is new in the outage.
	// A cancel is a stop, not a server failure, so it never starts or changes an outage.
	bool RecordFailure(const std::string& server, Error error, Clock::time_point now)
	{
		if (error == Error::Canceled)
		{
			return false;
		}
		std::lock_guard<std::mutex> lock(m_mutex);
		Outage& outage = m_outages[server];
		const bool started = outage.failures == 0;
		if (started)
		{
			outage.since = now;
		}
		const bool newCause = outage.causes.insert(error).second;
		outage.failures++;
		return started || newCause;
	}

	// The outage a success ends, if there is one.
	std::optional<Ended> RecordSuccess(const std::string& server, Clock::time_point now)
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		const auto found = m_outages.find(server);
		if (found == m_outages.end())
		{
			return std::nullopt;
		}
		const Ended ended{now - found->second.since, found->second.failures};
		m_outages.erase(found);
		return ended;
	}

private:
	struct Outage
	{
		Clock::time_point since{};
		std::set<Error> causes;
		int failures{0};
	};

	std::mutex m_mutex;
	std::map<std::string, Outage> m_outages;
};

} // namespace network::nntp

#endif
