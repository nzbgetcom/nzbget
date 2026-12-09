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

#include "DiskComponent.h"

#include <algorithm>
#include <functional>
#include <limits>
#include <numeric>
#include <ranges>

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/use_awaitable.hpp>

namespace asio = boost::asio;

namespace disk
{

size_t DiskComponent::ChannelCapacity(size_t connections, size_t lanes)
{
	// Saturates rather than wraps for an absurd connection count.
	constexpr size_t LIMIT = std::numeric_limits<size_t>::max();
	const size_t slots = connections > LIMIT / SLOTS_PER_CONNECTION ? LIMIT : connections * SLOTS_PER_CONNECTION;
	return std::max<size_t>(1, slots / lanes + (slots % lanes != 0));
}

DiskComponent::DiskComponent(async::ExecutorPool& pool, size_t connections)
{
	const size_t capacity = ChannelCapacity(connections, pool.Size());
	try
	{
		for (size_t i = 0; i < pool.Size(); ++i)
		{
			const async::Executor executor = pool.At(i);
			m_lanes.push_back(std::make_unique<Lane>(executor, capacity));
			asio::co_spawn(executor, Consume(*m_lanes.back(), m_gate.Enter()), asio::detached);
		}
	}
	catch (...)
	{
		// No destructor runs when the constructor throws: close the lanes so the spawned consumers exit.
		Stop();
		throw;
	}
}

DiskComponent::~DiskComponent() { Stop(); }

size_t DiskComponent::AssignLane() noexcept
{
	const size_t count = m_lanes.size();
	const size_t start = m_next.fetch_add(1, std::memory_order_relaxed);
	// Offsets from start: min_element keeps the first of equal depths, so ties rotate round-robin.
	const auto offset =
		std::ranges::min_element(std::views::iota(size_t{0}, count), {}, [&](size_t i)
								 { return m_lanes[(start + i) % count]->depth.load(std::memory_order_relaxed); });
	return (start + *offset) % count;
}

async::Awaitable<bool> DiskComponent::Send(size_t lane, std::function<void()> op)
{
	Lane& target = *m_lanes[lane];
	// Counted before the push: the consumer may run the op before the push returns.
	target.depth.fetch_add(1, std::memory_order_relaxed);
	// try_send moves op only on success.
	if (target.channel.try_send(async::ErrorCode{}, std::move(op)))
	{
		co_return true;
	}
	// cppcheck-suppress accessMoved
	auto [ec] =
		co_await target.channel.async_send(async::ErrorCode{}, std::move(op), asio::as_tuple(asio::use_awaitable));
	// shortcut: a cancelled Send leaves depth +1 on its lane; add a per-op guard once Sends get cancelled.
	// Nothing below may touch the component: Stop() does not wait for this coroutine.
	co_return !ec;
}

bool DiskComponent::TrySend(size_t lane, std::function<void()> op) noexcept
{
	Lane& target = *m_lanes[lane];
	target.depth.fetch_add(1, std::memory_order_relaxed);
	if (target.channel.try_send(async::ErrorCode{}, std::move(op)))
	{
		return true;
	}
	target.depth.fetch_sub(1, std::memory_order_relaxed);
	return false;
}

size_t DiskComponent::FailedOps() const noexcept
{
	return std::transform_reduce(m_lanes.begin(), m_lanes.end(), size_t{0}, std::plus<>{},
								 [](const auto& lane) { return lane->failedOps.load(std::memory_order_relaxed); });
}

// Sends waiting for room are queued by the channel, so draining the lanes covers them too.
void DiskComponent::Stop() noexcept
{
	std::ranges::for_each(m_lanes, [](auto& lane) { lane->channel.close(); });
	m_gate.WaitIdle();
}

async::Awaitable<void> DiskComponent::Consume(Lane& lane, async::WorkGate::Ticket ticket)
{
	for (;;)
	{
		auto [ec, op] = co_await lane.channel.async_receive(asio::as_tuple(asio::use_awaitable));
		if (ec)
		{
			co_return;
		}
		try
		{
			op();
		}
		catch (...)
		{
			lane.failedOps.fetch_add(1, std::memory_order_relaxed);
		}
		lane.depth.fetch_sub(1, std::memory_order_relaxed);
	}
}

} // namespace disk
