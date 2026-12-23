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
	if (m_fullSavePending)
	{
		return false;
	}
	if (m_inFlight)
	{
		m_dirty = true;
		return false;
	}
	m_inFlight = true;
	return true;
}

bool ProgressCommitGate::BeginSave()
{
	std::lock_guard<std::mutex> lock(m_mutex);
	if (m_inFlight)
	{
		m_fullSavePending = true;
		m_dirty = false;
		return false;
	}
	m_fullSavePending = false;
	m_dirty = false;
	return true;
}

ProgressCommitGate::EndAction ProgressCommitGate::End()
{
	std::lock_guard<std::mutex> lock(m_mutex);
	m_inFlight = false;
	if (m_fullSavePending)
	{
		m_dirty = false;
		return EndAction::SaveFull;
	}
	return std::exchange(m_dirty, false) ? EndAction::SaveProgress : EndAction::None;
}

bool ProgressCommitGate::TakePendingFullSave()
{
	std::lock_guard<std::mutex> lock(m_mutex);
	return std::exchange(m_fullSavePending, false);
}
