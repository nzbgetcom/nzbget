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

#ifndef NETWORK_STEADY_CLOCK_H
#define NETWORK_STEADY_CLOCK_H

#include <chrono>
#include <cstdint>

namespace network
{

/// Monotonic milliseconds: session spacing must not be released or held by a wall-clock step.
inline int64_t SteadyNowMs()
{
	return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
		.count();
}

/// Monotonic seconds for dial gates and retry timing. The epoch is arbitrary, so nothing persists it.
inline int64_t SteadyNowSeconds() { return SteadyNowMs() / 1000; }

}

#endif // NETWORK_STEADY_CLOCK_H
