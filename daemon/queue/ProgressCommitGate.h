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

#ifndef PROGRESS_COMMIT_GATE_H
#define PROGRESS_COMMIT_GATE_H

#include <condition_variable>
#include <mutex>

/// Admits one progress commit at a time: two commits would write the same temp file. A save requested while a
/// commit is in flight sets a dirty flag, which End() returns so the owner saves once more.
class ProgressCommitGate
{
public:
	/// @return false when a commit is in flight; the save is then marked dirty and must not commit.
	bool TryBegin();
	/// Ends the commit in flight. @return true when a save was requested meanwhile.
	bool End();
	/// Blocks until no commit is in flight. A full save calls it first, so no commit can rename over it.
	void WaitIdle();

private:
	std::mutex m_mutex;
	std::condition_variable m_idle;
	bool m_inFlight = false;
	bool m_dirty = false;
};

#endif // PROGRESS_COMMIT_GATE_H
