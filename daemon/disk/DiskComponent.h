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

#ifndef DISK_COMPONENT_H
#define DISK_COMPONENT_H

#include <atomic>
#include <cstddef>
#include <functional>
#include <memory>
#include <vector>

#include <boost/asio/experimental/concurrent_channel.hpp>

#include "Async.h"
#include "OpenFiles.h"
#include "WorkerService.h"

namespace disk
{

/// Disk side of article writes: one bounded channel per disk thread. An article stays on one lane (AssignLane),
/// so its ops run in order.
class DiskComponent final : public async::Component, public async::WorkerService
{
public:
	/// Queue slots per connection. A slot holds one write of at most about 256 KiB, so the lanes hold about 512 KiB
	/// per connection. This bound is aggregate and is the memory cost of buffering ahead of the disk: raising it
	/// trades RAM for fewer socket waits.
	static constexpr size_t SLOTS_PER_CONNECTION = 2;

	/// Capacity of each lane. The lanes together hold SLOTS_PER_CONNECTION slots per connection.
	static size_t ChannelCapacity(size_t connections, size_t lanes);

	DiskComponent(async::ExecutorPool& pool, size_t connections);
	~DiskComponent() override;
	DiskComponent(const DiskComponent&) = delete;
	DiskComponent& operator=(const DiskComponent&) = delete;

	/// Least-loaded lane; ties rotate. Lane indexes given to Send and TrySend must come from here.
	size_t AssignLane() noexcept;

	/// The output handles of every disk op. Declared before the lanes, so it outlives them.
	OpenFiles& Files() noexcept { return m_openFiles; }

	/// Queues op, waiting only while the lane is full. @return true when op is queued, not run; false when the lane
	/// is closed or the send is cancelled, and op is not queued. Ops queued before Stop() still run. Nothing after the
	/// await touches the component: its coroutine may resume after the owner has destroyed it.
	async::Awaitable<bool> Send(size_t lane, std::function<void()> op);

	/// Queues op without waiting. @return false when the lane is full or stopped; op is dropped.
	bool TrySend(size_t lane, std::function<void()> op) noexcept;

	/// Runs work on the least-loaded disk lane and waits for it. Accepted work always runs to completion even if
	/// the caller's wait is cancelled; its exception is rethrown here.
	async::Awaitable<bool> Run(std::function<void()> work) override;

	/// Closes the lanes, runs what is queued and returns when the consumers have exited. The disk pool must keep
	/// running until then. Must not be called from an op, nor from a thread of the disk pool.
	void Stop() noexcept override;


private:
	// Destroyed last: queued ops still use these handles while the lanes drain.
	OpenFiles m_openFiles;

	// Move-only lane item: the depth token is shared with the lane, so an item dropped by a cancelled send still
	// restores the depth after the lane is gone. One item owns one +1 until it is destroyed or overwritten.
	class WorkItem
	{
	public:
		WorkItem() = default;
		WorkItem(std::shared_ptr<std::atomic<size_t>> depth, std::function<void()> op)
			: m_depth(std::move(depth)), m_op(std::move(op))
		{
			m_depth->fetch_add(1, std::memory_order_relaxed);
		}

		WorkItem(WorkItem&& other) noexcept = default;

		WorkItem& operator=(WorkItem&& other) noexcept
		{
			if (this != &other)
			{
				if (m_depth)
				{
					m_depth->fetch_sub(1, std::memory_order_relaxed);
				}
				m_depth = std::move(other.m_depth);
				m_op = std::move(other.m_op);
			}
			return *this;
		}

		WorkItem(const WorkItem&) = delete;
		WorkItem& operator=(const WorkItem&) = delete;

		~WorkItem()
		{
			if (m_depth)
			{
				m_depth->fetch_sub(1, std::memory_order_relaxed);
			}
		}

		void Run() { m_op(); }

	private:
		std::shared_ptr<std::atomic<size_t>> m_depth;
		std::function<void()> m_op;
	};

	using Channel = boost::asio::experimental::concurrent_channel<void(async::ErrorCode, WorkItem)>;

	struct Lane
	{
		Lane(async::Executor executor, size_t capacity)
			: channel(executor, capacity), depth(std::make_shared<std::atomic<size_t>>(0))
		{
		}

		Channel channel;
		// Queued and running items; AssignLane prefers the lowest. Shared with items so a cancelled send can
		// restore it even if the lane has already been destroyed.
		std::shared_ptr<std::atomic<size_t>> depth;
	};

	static async::Awaitable<void> Consume(Lane& lane, async::WorkGate::Ticket ticket);

	async::WorkGate m_gate; // consumers; Stop waits for them
	std::vector<std::unique_ptr<Lane>> m_lanes;
	std::atomic<size_t> m_next{0};
};

} // namespace disk

namespace async
{

template <> struct ComponentTraits<disk::DiskComponent>
{
	static constexpr ComponentId Id = ComponentId::Disk;
	static constexpr std::string_view Name = "disk";
};

} // namespace async

#endif // DISK_COMPONENT_H
