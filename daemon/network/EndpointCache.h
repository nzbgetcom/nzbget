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

#ifndef NETWORK_ENDPOINT_CACHE_H
#define NETWORK_ENDPOINT_CACHE_H

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>

#include "HostResolver.h"
#include "Network.h"

namespace network
{

/**
 * Short-lived host:port to endpoints cache. Callers await every call; the implementation keeps its
 * state on its own executor. A cached failure is empty Endpoints.
 */
class EndpointCache
{
public:
	using Clock = std::chrono::steady_clock;

	virtual ~EndpointCache() = default;
	virtual Awaitable<std::optional<Endpoints>> Find(std::string host, uint16_t port, IPVersion version,
													 Clock::time_point now) = 0;
	virtual Awaitable<void> Store(std::string host, uint16_t port, IPVersion version, Endpoints endpoints,
								  Clock::time_point now) = 0;
	virtual Awaitable<void> Invalidate(std::string host, uint16_t port, IPVersion version) = 0;
};

/**
 * Endpoints of host:port: the cache's answer when it has one, otherwise ResolveHost. Only a definitive DNS failure
 * is cached, as an empty answer. A caller whose dial to the endpoints fails invalidates the entry.
 */
Awaitable<Result<Endpoints>> ResolveCached(EndpointCache& cache, Executor executor, std::string host, uint16_t port,
	IPVersion version, std::chrono::milliseconds timeout);

} // namespace network

#endif // NETWORK_ENDPOINT_CACHE_H
