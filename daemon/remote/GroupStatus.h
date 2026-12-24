/*
 *  This file is part of nzbget. See <https://nzbget.com>.
 *
 *  Copyright (C) 2007-2019 Andrey Prygunkov <hugbug@users.sourceforge.net>
 *  Copyright (C) 2023-2026 Denis <denis@nzbget.com>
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

#ifndef REMOTE_GROUP_STATUS_H
#define REMOTE_GROUP_STATUS_H

class NzbInfo;

namespace remote
{

// The state of a queue script job that waits for the group.
enum class QueueScript
{
	None,
	Queued,
	Executing
};

// What the queue knows about a group beyond its own fields. queueScript is set only for a group waiting in post-process
// stage ptQueued; GroupStatus reads it before the stage name.
struct GroupStatusContext
{
	QueueScript queueScript{QueueScript::None};
};

// The status the web UI and the RPC clients show for a group in the queue.
const char* GroupStatus(NzbInfo& nzbInfo, const GroupStatusContext& context);

} // namespace remote

#endif
