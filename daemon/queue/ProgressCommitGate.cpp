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

#include <utility>

#include "ProgressCommitGate.h"

bool ProgressCommitGate::TryBegin()
{
	std::lock_guard<std::mutex> lock(m_mutex);
	if (m_inFlight)
	{
		m_dirty = true;
		return false;
	}
	m_inFlight = true;
	return true;
}

bool ProgressCommitGate::End()
{
	// Notified under the lock: a waiter that sees the gate idle may destroy the owner, and the condition variable with it.
	std::lock_guard<std::mutex> lock(m_mutex);
	m_inFlight = false;
	m_idle.notify_all();
	return std::exchange(m_dirty, false);
}

void ProgressCommitGate::WaitIdle()
{
	std::unique_lock<std::mutex> lock(m_mutex);
	m_idle.wait(lock, [this] { return !m_inFlight; });
}
