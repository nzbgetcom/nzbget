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
#include "Log.h"

#include <algorithm>
#include <exception>
#include <functional>
#include <limits>

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/bind_cancellation_slot.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/this_coro.hpp>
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
			asio::co_spawn(executor, Consume(*m_lanes.back(), m_gate.Enter().value()), asio::detached);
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
	// Offsets from start: keep the first of equal depths, so ties rotate round-robin.
	size_t best = start % count;
	size_t bestDepth = m_lanes[best]->depth->load(std::memory_order_relaxed);
	for (size_t i = 1; i < count; ++i)
	{
		const size_t lane = (start + i) % count;
		const size_t depth = m_lanes[lane]->depth->load(std::memory_order_relaxed);
		if (depth < bestDepth)
		{
			best = lane;
			bestDepth = depth;
		}
	}
	return best;
}

async::Awaitable<bool> DiskComponent::Send(size_t lane, std::function<void()> op)
{
	Lane& target = *m_lanes[lane];
	// The item counts its depth before the try_send: the consumer may run it before the send returns.
	WorkItem item(target.depth, std::move(op));
	if (target.channel.try_send(async::ErrorCode{}, std::move(item)))
	{
		co_return true;
	}
	auto [ec] =
		// cppcheck-suppress accessMoved
		co_await target.channel.async_send(async::ErrorCode{}, std::move(item), asio::as_tuple(asio::use_awaitable));
	// The item restores the depth when the channel drops it or the consumer finishes it. Nothing below may touch
	// the component: Stop() does not wait for this coroutine.
	co_return !ec;
}

bool DiskComponent::TrySend(size_t lane, std::function<void()> op) noexcept
{
	Lane& target = *m_lanes[lane];
	WorkItem item(target.depth, std::move(op));
	return target.channel.try_send(async::ErrorCode{}, std::move(item));
}

async::Awaitable<bool> DiskComponent::Run(std::function<void()> work)
{
	const async::Executor executor = co_await asio::this_coro::executor;
	const size_t lane = AssignLane();
	boost::asio::experimental::concurrent_channel<void(async::ErrorCode, std::exception_ptr)> done(executor, 1);

	// The wrapper moves the user work and catches everything: accepted work must report exactly once, and the
	// worker lane must survive its exceptions. done lives in this frame until its one result arrives.
	std::function<void()> task = [work = std::move(work), &done]() mutable
	{
		std::exception_ptr failure;
		try
		{
			work();
		}
		catch (...)
		{
			failure = std::current_exception();
		}
		done.try_send(async::ErrorCode{}, std::move(failure));
	};

	Lane& target = *m_lanes[lane];
	WorkItem item(target.depth, std::move(task));
	bool accepted = target.channel.try_send(async::ErrorCode{}, std::move(item));
	if (!accepted)
	{
		// cppcheck-suppress accessMoved
		auto [ec] = co_await target.channel.async_send(async::ErrorCode{}, std::move(item),
													  asio::as_tuple(asio::use_awaitable));
		accepted = !ec;
	}
	if (!accepted)
	{
		co_return false;
	}

	// Once accepted, the work always runs: do not let caller cancellation abandon its completion wait.
	const std::exception_ptr failure =
		co_await done.async_receive(asio::bind_cancellation_slot(asio::cancellation_slot{}, asio::use_awaitable));
	if (failure)
	{
		std::rethrow_exception(failure);
	}
	co_return true;
}

// Sends waiting for room are queued by the channel, so draining the lanes covers them too.
void DiskComponent::Stop() noexcept
{
	for (auto& lane : m_lanes)
	{
		lane->channel.close();
	}
	m_gate.CloseAndWait();
}

async::Awaitable<void> DiskComponent::Consume(Lane& lane, async::WorkGate::Ticket ticket)
{
	for (;;)
	{
		auto [ec, item] = co_await lane.channel.async_receive(asio::as_tuple(asio::use_awaitable));
		if (ec)
		{
			co_return;
		}
		try
		{
			item.Run();
		}
		catch (const std::exception& e)
		{
			error("Disk operation failed: %s", e.what());
		}
		catch (...)
		{
			error("Disk operation failed with an unknown exception");
		}
		// item's destructor releases its share of the lane depth after the op finishes.
	}
}

} // namespace disk
