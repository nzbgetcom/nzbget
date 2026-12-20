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

#ifndef MAIN_ASYNC_RUNTIME_H
#define MAIN_ASYNC_RUNTIME_H

#include <atomic>

#include "Runtime.h"

class NZBGet;

using AsyncRuntime = async::Runtime<NZBGet>;

// Set by RunMain() for the runtime's lifetime. Callers reach components through it with GetComponent() and
// no null check, so they must run after the component's AddComponent(). The RPC server and Scheduler stop
// before the runtime stops its components, which keeps them from calling in during teardown.
extern std::atomic<AsyncRuntime*> g_App;

#endif // MAIN_ASYNC_RUNTIME_H
