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

#ifndef ASYNC_WORKER_SERVICE_H
#define ASYNC_WORKER_SERVICE_H

#include <functional>

#include "Async.h"

namespace async
{

/// Runs one blocking job on a bounded worker lane and reports its result to the caller.
class WorkerService
{
public:
	virtual ~WorkerService() = default;

	/// Queues @p work on a worker lane and waits for it to finish.
	/// @return true when the work ran to completion; false when the service is stopped or the queue wait was
	/// cancelled, in which case the work never ran. An exception thrown by the work is rethrown here.
	virtual Awaitable<bool> Run(std::function<void()> work) = 0;
};

} // namespace async

#endif // ASYNC_WORKER_SERVICE_H
