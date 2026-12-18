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

#ifndef NETWORK_NNTP_SERVER_STATUS_LATENCY_H
#define NETWORK_NNTP_SERVER_STATUS_LATENCY_H

#include <chrono>
#include <cstddef>
#include <map>
#include <mutex>
#include <optional>

namespace network::nntp
{

/// Wait for the status line of a BODY request, per server: from the request reaching the head of the pipeline to
/// its status line. Budget is the RFC 6298 retransmission timer (smoothed mean plus four variances), kept between
/// FLOOR and CEILING. Until MIN_SAMPLES are observed there is no budget, so the article deadline alone applies.
/// The mutex is a leaf: nothing else is locked while it is held.
class ServerStatusLatency final
{
public:
	static constexpr size_t MIN_SAMPLES = 20;
	static constexpr std::chrono::milliseconds FLOOR{10000};
	static constexpr std::chrono::milliseconds CEILING{120000};

	/// Budget for the next status line, or nullopt until MIN_SAMPLES were observed.
	std::optional<std::chrono::milliseconds> Budget(int serverId) const;
	/// Samples are censored: a wait past the budget ends the session and is never observed, so the estimate sees only
	/// the waits that fit the budget and is biased low.
	void Observe(int serverId, std::chrono::milliseconds wait);
	/// Forgets every server; called when the server list changes.
	void Clear();

private:
	struct Estimate
	{
		double smoothed{0}; // milliseconds
		double variance{0}; // milliseconds
		size_t samples{0};
	};

	mutable std::mutex m_mutex;
	std::map<int, Estimate> m_servers;
};

} // namespace network::nntp

#endif // NETWORK_NNTP_SERVER_STATUS_LATENCY_H
