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
#include <exception>
#include <functional>
#include <memory>
#include <vector>

#include "HostResolver.h"
#include "Transport.h"

namespace network
{

class StreamConnector;

/// A dialed stream and the endpoint that produced it.
struct DialedTransport
{
	std::shared_ptr<Transport> transport;
	tcp::endpoint endpoint;
};

using DialAttempt = std::function<Awaitable<Result<std::shared_ptr<Transport>>>(Executor, tcp::endpoint)>;

// RFC 8305 default delay between the starts of two endpoints; make it configurable when a server needs a different value.
inline constexpr std::chrono::milliseconds ATTEMPT_DELAY{250};

/**
 * Happy Eyeballs (RFC 8305): endpoints start one after another, each @p attemptDelay after the previous one, and a
 * failed endpoint starts the next one at once. Zero starts them all at once. The first connected endpoint wins
 * and the others are cancelled. TLS runs once on the winner when @p tls is set; its transport failure moves on to the
 * other endpoints, a verification failure is returned at once. @p options.connectTimeout bounds the whole dial,
 * including retry rounds.
 */
Awaitable<Result<DialedTransport>> Dial(Executor executor, Endpoints endpoints, StreamConnector& connector,
	Options options, std::shared_ptr<ssl::context> tls, std::chrono::milliseconds attemptDelay = ATTEMPT_DELAY);

/// Convenience overload that dials with a DirectStreamConnector kept alive in the coroutine frame.
Awaitable<Result<DialedTransport>> Dial(Executor executor, Endpoints endpoints,
	Options options, std::shared_ptr<ssl::context> tls, std::chrono::milliseconds attemptDelay = ATTEMPT_DELAY);

namespace detail
{

/** True for failures another endpoint could avoid: connect and TLS transport errors, timeout, lost connection. */
bool IsAddressFailure(Error error) noexcept;

/** Picks the error that best explains a failed race: decisive TLS/config errors win, then Canceled, Timeout,
	ResourceExhausted, and finally ConnectFailed. */
Error ChooseError(const std::vector<std::exception_ptr>& errors);

/** The race behind Dial, with the connect step supplied by @p attempt. Exposed for tests. */
Awaitable<Result<DialedTransport>> DialUsing(Executor executor, Endpoints endpoints,
	DialAttempt attempt, std::chrono::milliseconds attemptDelay = ATTEMPT_DELAY);

}

}

#endif // NETWORK_DIAL_H
