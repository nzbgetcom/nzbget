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

#ifndef ASYNC_THREAD_PLAN_H
#define ASYNC_THREAD_PLAN_H

#include <algorithm>
#include <cstddef>

namespace async
{

// Upper bound of every pool size. MakeThreadPlan caps automatic sizes; Options clamps configured ones.
inline constexpr size_t MAX_POOL_THREADS = 99;

struct ThreadPlan
{
	size_t network;
	size_t disk;
};

// Automatic sizes take a quarter of the cores for disk and the rest for network, never more than the connection
// count or MAX_POOL_THREADS. Work comes from connections, so threads beyond their count mostly wait. A configured
// size is used as given; the automatic size of the other pool takes the cores it leaves. On a single core the two
// pools make two threads.
inline ThreadPlan MakeThreadPlan(size_t cores, size_t connections, size_t networkOverride, size_t diskOverride)
{
	const auto remaining = [](size_t total, size_t used) { return total > used ? total - used : size_t{0}; };
	const auto automatic = [connections](size_t limit)
	{ return std::max<size_t>(1, std::min({limit, connections, MAX_POOL_THREADS})); };

	const size_t disk = diskOverride > 0 ? diskOverride
						: automatic(std::min(cores / 4, networkOverride > 0 ? remaining(cores, networkOverride) : cores));
	const size_t network = networkOverride > 0 ? networkOverride : automatic(remaining(cores, disk));
	return ThreadPlan{.network = network, .disk = disk};
}

} // namespace async

#endif // ASYNC_THREAD_PLAN_H
