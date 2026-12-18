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

#include "HostResolver.h"
#include "EndpointCache.h"

#include <algorithm>
#include <boost/asio/as_tuple.hpp>
#include <boost/asio/cancel_after.hpp>
#include <boost/asio/cancellation_type.hpp>
#include <boost/asio/this_coro.hpp>
#include <cstdint>
#include <limits>

namespace network
{

namespace
{

/// Zero or less means no deadline; cancel_after(0) would cancel at once.
/// shortcut: a year instead of an unbounded wait, upgrade if Asio takes "no deadline" directly.
std::chrono::milliseconds DeadlineOf(std::chrono::milliseconds timeout) noexcept
{
	return timeout > std::chrono::milliseconds::zero() ? timeout : std::chrono::hours{24 * 365};
}

}

Awaitable<Result<Endpoints>> ResolveHost(Executor executor, std::string_view host, int port,
	IPVersion ipVersion, std::chrono::milliseconds timeout)
{
	if (port < 0 || port > std::numeric_limits<uint16_t>::max())
	{
		co_return Result<Endpoints>{Error::ResolveFailed};
	}

	// Literal addresses skip the resolver: its single worker per io_context would queue them behind a stalled lookup.
	ErrorCode addressEc;
	const auto address = asio::ip::make_address(host, addressEc);
	Endpoints resolved;
	if (!addressEc)
	{
		resolved.emplace_back(address, static_cast<uint16_t>(port));
	}
	else
	{
		tcp::resolver resolver{executor};
		auto [ec, results] = co_await resolver.async_resolve(host, std::to_string(port), tcp::resolver::numeric_service,
				asio::cancel_after(DeadlineOf(timeout), asio::as_tuple(asio::deferred)));

		if (ec == asio::error::operation_aborted)
		{
			const auto state = co_await asio::this_coro::cancellation_state;
			co_return Result<Endpoints>{state.cancelled() != asio::cancellation_type::none ? Error::Canceled : Error::Timeout};
		}
		// Temporary failure says nothing about the host, so it must not be negatively cached.
		if (ec == asio::error::host_not_found_try_again)
		{
			co_return Result<Endpoints>{Error::Timeout};
		}
		if (ec)
		{
			co_return Result<Endpoints>{FromAsio(ec)};
		}

		for (const auto& entry : results)
		{
			resolved.push_back(entry.endpoint());
		}
	}

	auto endpoints = OrderEndpoints(resolved, ipVersion);
	if (endpoints.empty())
	{
		co_return Result<Endpoints>{Error::ResolveFailed};
	}
	co_return Result<Endpoints>{std::move(endpoints)};
}

// Coroutine parameters must own their data: the frame outlives the caller's temporaries.
// cppcheck-suppress passedByValue
Awaitable<Result<Endpoints>> ResolveCached(EndpointCache& cache, Executor executor, std::string host, uint16_t port,
	IPVersion version, std::chrono::milliseconds timeout)
{
	if (auto cached = co_await cache.Find(host, port, version, EndpointCache::Clock::now()))
	{
		if (cached->empty())
		{
			co_return Error::ResolveFailed;
		}
		co_return Result<Endpoints>{std::move(*cached)};
	}

	auto resolved = co_await ResolveHost(executor, host, port, version, timeout);
	if (resolved.has_error())
	{
		// Temporary failures say nothing about the host, so only a definitive one is cached.
		if (resolved.error() == Error::ResolveFailed)
		{
			co_await cache.Store(host, port, version, Endpoints{}, EndpointCache::Clock::now());
		}
		co_return resolved.error();
	}
	co_await cache.Store(host, port, version, resolved.value(), EndpointCache::Clock::now());
	co_return Result<Endpoints>{std::move(resolved.value())};
}

/** Keeps only the families allowed by `ipVersion` and interleaves them, IPv6 first, so dialing alternates families. */
Endpoints OrderEndpoints(const Endpoints& resolved, IPVersion ipVersion)
{
	Endpoints v4;
	Endpoints v6;
	for (const auto& endpoint : resolved)
	{
		if (endpoint.address().is_v4() && ipVersion != IPVersion::V6)
		{
			v4.push_back(endpoint);
		}
		else if (endpoint.address().is_v6() && ipVersion != IPVersion::V4)
		{
			v6.push_back(endpoint);
		}
	}

	Endpoints endpoints;
	endpoints.reserve(v4.size() + v6.size());
	for (size_t i = 0; i < std::max(v4.size(), v6.size()); ++i)
	{
		if (i < v6.size())
		{
			endpoints.push_back(v6[i]);
		}
		if (i < v4.size())
		{
			endpoints.push_back(v4[i]);
		}
	}
	return endpoints;
}

}
