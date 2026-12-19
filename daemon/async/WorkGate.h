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

#ifndef ASYNC_WORK_GATE_H
#define ASYNC_WORK_GATE_H

#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <optional>
#include <utility>

#include "Types.h"

namespace async
{

/// Counts the operations a component has started on an executor it does not own, so the owner can wait for
/// them to finish before it is destroyed. A Ticket counts from Enter() until it is destroyed, including when
/// an operation is abandoned and its frame is destroyed unfinished.
/// Enter() and CloseAndWait() share one mutex: once CloseAndWait() has begun, no new count can start.
class WorkGate final
{
public:
	class Ticket final
	{
	public:
		Ticket(Ticket&& other) noexcept : m_gate(std::exchange(other.m_gate, nullptr)) {}
		~Ticket()
		{
			if (m_gate) m_gate->Leave();
		}
		Ticket(const Ticket&) = delete;
		Ticket& operator=(const Ticket&) = delete;
		Ticket& operator=(Ticket&&) = delete;

	private:
		friend class WorkGate;
		explicit Ticket(WorkGate& gate) noexcept : m_gate(&gate) {}
		WorkGate* m_gate;
	};

	/// @return A ticket, or nothing when the gate is closed and the operation must not start.
	std::optional<Ticket> Enter()
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		if (!m_open)
		{
			return std::nullopt;
		}
		++m_count;
		return Ticket(*this);
	}

	/// Refuses new operations and returns once the counted ones have released their Tickets. Must not run on an
	/// executor where a counted operation is queued, or it waits for itself. The executors must keep running until
	/// it returns, or a counted operation that never runs never releases its Ticket.
	void CloseAndWait() noexcept
	{
		std::unique_lock<std::mutex> lock(m_mutex);
		m_open = false;
		m_idle.wait(lock, [this] { return m_count == 0; });
	}

private:
	void Leave() noexcept
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		if (--m_count == 0)
		{
			m_idle.notify_all();
		}
	}

	std::mutex m_mutex;
	std::condition_variable m_idle;
	size_t m_count{0};
	bool m_open{true};
};

/// Posts fn to executor as a counted operation: the gate's CloseAndWait() waits for it. Dropped when the gate is
/// closed or the post cannot be queued; the caller is then stopping and fn would only touch released state.
/// @return true when fn was queued.
template <typename Fn> bool PostCounted(WorkGate& gate, const Executor& executor, Fn fn) noexcept
{
	try
	{
		auto counted = gate.Enter();
		if (!counted)
		{
			return false;
		}
		asio::post(executor, [ticket = std::move(*counted), op = std::move(fn)]() mutable { op(); });
		return true;
	}
	catch (...)
	{
		// Not queued: the executor cannot take another handler.
		return false;
	}
}

} // namespace async

#endif // ASYNC_WORK_GATE_H
