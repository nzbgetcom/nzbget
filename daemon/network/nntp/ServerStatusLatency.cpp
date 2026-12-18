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

#include "ServerStatusLatency.h"

#include <algorithm>
#include <cmath>
#include <new>

namespace network::nntp
{

std::optional<std::chrono::milliseconds> ServerStatusLatency::Budget(int serverId) const
{
	std::lock_guard<std::mutex> lock(m_mutex);
	const auto it = m_servers.find(serverId);
	if (it == m_servers.end() || it->second.samples < MIN_SAMPLES)
	{
		return std::nullopt;
	}
	const double timer = it->second.smoothed + 4 * it->second.variance;
	const auto bounded = std::clamp(timer, static_cast<double>(FLOOR.count()), static_cast<double>(CEILING.count()));
	return std::chrono::milliseconds(static_cast<std::chrono::milliseconds::rep>(bounded));
}

// RFC 6298 section 2: the first sample sets the mean and half of it as the variance; later ones move both by 1/8
// and 1/4. The estimate is a hint: if it cannot grow, the next budget is simply missing.
void ServerStatusLatency::Observe(int serverId, std::chrono::milliseconds wait)
{
	const auto sample = static_cast<double>(wait.count());
	try
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		Estimate& estimate = m_servers[serverId];
		if (estimate.samples == 0)
		{
			estimate.smoothed = sample;
			estimate.variance = sample / 2;
		}
		else
		{
			estimate.variance = 0.75 * estimate.variance + 0.25 * std::fabs(estimate.smoothed - sample);
			estimate.smoothed = 0.875 * estimate.smoothed + 0.125 * sample;
		}
		estimate.samples++;
	}
	catch (const std::bad_alloc&)
	{
	}
}

void ServerStatusLatency::Clear()
{
	std::lock_guard<std::mutex> lock(m_mutex);
	m_servers.clear();
}

} // namespace network::nntp
