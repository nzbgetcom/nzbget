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

#include <mutex>

/// Admits one progress commit at a time: two would write the same temp file. A progress save requested meanwhile sets
/// a dirty flag; a full save, which cannot wait under the queue guard, marks itself pending and supersedes it. End()
/// reports what the owner must save once more.
class ProgressCommitGate
{
public:
	enum class EndAction
	{
		None,
		SaveProgress,
		SaveFull,
	};

	/// @return false when a progress commit cannot start; a save requested during an in-flight commit is marked dirty,
	/// while a pending full save supersedes it without marking anything.
	bool TryBegin();
	/// Admits a full save without blocking. @return false when a progress commit is in flight; the full save is then
	/// pending until End() reports SaveFull.
	bool BeginSave();
	/// Ends the commit in flight and reports what must run after it.
	EndAction End();
	/// Claims a pending full save under the queue guard, so it runs once even if a synchronous save already covered it.
	bool TakePendingFullSave();

private:
	std::mutex m_mutex;
	bool m_inFlight = false;
	bool m_dirty = false;
	bool m_fullSavePending = false;
};

#endif // PROGRESS_COMMIT_GATE_H
