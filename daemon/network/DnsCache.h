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

#ifndef NETWORK_DNS_CACHE_H
#define NETWORK_DNS_CACHE_H

#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <tuple>

#include "EndpointCache.h"
#include "HostResolver.h"
#include "Network.h"

namespace network
{

/**
 * Short-lived host:port to endpoints cache. An empty answer is cached as a
 * failure for a shorter time. The cache is best effort:
 * a call that fails with an exception behaves as a miss, and a miss is always correct.
 */
class DnsCache final : public EndpointCache
{
public:
	using Clock = EndpointCache::Clock;

	static constexpr size_t MAX_ENTRIES = 64;
	static constexpr auto POSITIVE_TTL = std::chrono::seconds{60};
	static constexpr auto NEGATIVE_TTL = std::chrono::seconds{5};

	/** The executor pool that owns @p executor must outlive this cache: the executor's implementation lives in its io_context. */
	explicit DnsCache(Executor executor);

	/** Returns std::nullopt on a miss or an expired entry; a cached failure returns an empty Endpoints. */
	Awaitable<std::optional<Endpoints>> Find(std::string host, uint16_t port, IPVersion version,
											 Clock::time_point now) override;
	Awaitable<void> Store(std::string host, uint16_t port, IPVersion version, Endpoints endpoints,
						  Clock::time_point now) override;
	Awaitable<void> Invalidate(std::string host, uint16_t port, IPVersion version) override;

	/**
	 * After Close(), new calls return at once: a miss, or no effect. A call that already passed the check
	 * is not cancelled: its owner must finish it before the executor stops.
	 */
	void Close() noexcept { m_closed.store(true, std::memory_order_release); }

private:
	using Key = std::tuple<std::string, uint16_t, IPVersion>;

	struct Entry
	{
		Endpoints endpoints;
		Clock::time_point expiresAt;
		uint64_t sequence;
	};

	Awaitable<std::optional<Endpoints>> FindOnExecutor(std::string host, uint16_t port, IPVersion version,
													   Clock::time_point now);
	Awaitable<void> StoreOnExecutor(std::string host, uint16_t port, IPVersion version, Endpoints endpoints,
									Clock::time_point now);
	Awaitable<void> InvalidateOnExecutor(std::string host, uint16_t port, IPVersion version);
	void Evict(Clock::time_point now);

	Executor m_executor;
	std::atomic<bool> m_closed{false};
	std::map<Key, Entry> m_entries;
	uint64_t m_sequence{0};
};

}

#endif // NETWORK_DNS_CACHE_H
