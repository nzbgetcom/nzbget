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

#ifndef NETWORK_NNTP_SESSION_PROBE_H
#define NETWORK_NNTP_SESSION_PROBE_H

#include <chrono>
#include <memory>

#include "Network.h"
#include "ConnectionSlot.h"
#include "NntpClient.h"

namespace network::nntp
{

// Stop() waits for the QUIT of each idle session, so a silent server must not hold shutdown: at the deadline the
// transport is cancelled and the QUIT fails. The coroutine owns the connection, so it is destroyed on the
// connection's own executor.
inline constexpr std::chrono::milliseconds QUIT_TIMEOUT{150};

/// Probes an idle session with DATE. Any reply but 400 proves it alive; a failed or silent exchange means it is gone.
Awaitable<bool> SessionAlive(NntpClient& client);

/// Sends QUIT on an idle session and lets its connection go. A connection that is not open ends at once.
Awaitable<void> QuitIdleSession(std::unique_ptr<ConnectionSlot> connection);

} // namespace network::nntp

#endif // NETWORK_NNTP_SESSION_PROBE_H
