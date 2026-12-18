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

#ifndef NETWORK_DIAL_H
#define NETWORK_DIAL_H

#include <chrono>
#include <functional>
#include <memory>

#include "Connection.h"
#include "HostResolver.h"

namespace network
{

using DialAttempt = std::function<Awaitable<Result<std::shared_ptr<Connection>>>(Executor, tcp::endpoint)>;

// RFC 8305 default delay between the starts of two endpoints; make it configurable when a server needs a different value.
inline constexpr std::chrono::milliseconds ATTEMPT_DELAY{250};

/**
 * Happy Eyeballs (RFC 8305): endpoints start one after another, each @p attemptDelay after the previous one, and a
 * failed endpoint starts the next one at once. Zero starts them all at once. The first TCP-connected endpoint wins
 * and the others are cancelled. TLS runs once on the winner when @p tls is set; its transport failure moves on to the
 * other endpoints, a verification failure is returned at once.
 */
Awaitable<Result<std::shared_ptr<Connection>>> Dial(Executor executor, Endpoints endpoints,
	Options options, std::shared_ptr<ssl::context> tls, std::chrono::milliseconds attemptDelay = ATTEMPT_DELAY);

namespace detail
{

/** The race behind Dial, with the connect step supplied by @p attempt. Exposed for tests. */
Awaitable<Result<std::shared_ptr<Connection>>> DialUsing(Executor executor, Endpoints endpoints,
	DialAttempt attempt, std::chrono::milliseconds attemptDelay = ATTEMPT_DELAY);

}

}

#endif // NETWORK_DIAL_H
