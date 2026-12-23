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

#include <algorithm>

#include "DnsCache.h"
#include "Log.h"

namespace network
{

DnsCache::DnsCache(Executor executor) : m_executor(std::move(executor))
{
}

Awaitable<std::optional<Endpoints>> DnsCache::Find(std::string host, uint16_t port, IPVersion version, Clock::time_point now)
{
	if (m_closed.load(std::memory_order_acquire))
	{
		co_return std::nullopt;
	}
	try
	{
		co_return co_await asio::co_spawn(m_executor, FindOnExecutor(std::move(host), port, version, now), asio::use_awaitable);
	}
	catch (...)
	{
		co_return std::nullopt;
	}
}

Awaitable<void> DnsCache::Store(std::string host, uint16_t port, IPVersion version, Endpoints endpoints, Clock::time_point now)
{
	if (m_closed.load(std::memory_order_acquire))
	{
		co_return;
	}
	try
	{
		co_await asio::co_spawn(m_executor, StoreOnExecutor(std::move(host), port, version, std::move(endpoints), now), asio::use_awaitable);
	}
	catch (...)
	{
		co_return;
	}
}

Awaitable<void> DnsCache::Invalidate(std::string host, uint16_t port, IPVersion version)
{
	if (m_closed.load(std::memory_order_acquire))
	{
		co_return;
	}
	try
	{
		co_await asio::co_spawn(m_executor, InvalidateOnExecutor(std::move(host), port, version), asio::use_awaitable);
	}
	catch (...)
	{
		co_return;
	}
}

// Bodies below run on m_executor and never await, so no other call can interleave with them.
Awaitable<std::optional<Endpoints>> DnsCache::FindOnExecutor(std::string host, uint16_t port, IPVersion version, Clock::time_point now)
{
	auto it = m_entries.find(Key{std::move(host), port, version});
	if (it == m_entries.end())
	{
		co_return std::nullopt;
	}
	if (now >= it->second.expiresAt)
	{
		m_entries.erase(it);
		co_return std::nullopt;
	}
	co_return it->second.endpoints;
}

Awaitable<void> DnsCache::StoreOnExecutor(std::string host, uint16_t port, IPVersion version, Endpoints endpoints, Clock::time_point now)
{
	Key key{std::move(host), port, version};
	if (!m_entries.contains(key) && m_entries.size() >= MAX_ENTRIES)
	{
		Evict(now);
	}
	const auto ttl = endpoints.empty() ? NEGATIVE_TTL : POSITIVE_TTL;
	m_entries.insert_or_assign(std::move(key), Entry{std::move(endpoints), now + ttl, m_sequence++});
	co_return;
}

Awaitable<void> DnsCache::InvalidateOnExecutor(std::string host, uint16_t port, IPVersion version)
{
	m_entries.erase(Key{std::move(host), port, version});
	co_return;
}

void DnsCache::Evict(Clock::time_point now)
{
	std::erase_if(m_entries, [now](const auto& item) { return now >= item.second.expiresAt; });
	if (m_entries.size() < MAX_ENTRIES)
	{
		return;
	}
	auto oldest = std::min_element(m_entries.begin(), m_entries.end(),
		[](const auto& a, const auto& b) { return a.second.sequence < b.second.sequence; });
	m_entries.erase(oldest);
}

}
