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

#ifndef NETWORK_TLS_TRANSPORT_H
#define NETWORK_TLS_TRANSPORT_H

#include <chrono>
#include <memory>
#include <optional>

#include "Network.h"
#include "SocketTransport.h"
#include "Transport.h"

namespace network
{

/**
 * TLS transport over a connected raw socket. Thread-confined except Cancel();
 * owns the shared SSL context for the full lifetime of its stream.
 */
class TlsTransport final
	: public SocketTransport<ssl::stream<tcp::socket>>
{
public:
	TlsTransport(Executor executor, Options options, std::shared_ptr<ssl::context> sslCtx, tcp::socket socket);
	TlsTransport(const TlsTransport&) = delete;
	TlsTransport& operator=(const TlsTransport&) = delete;
	TlsTransport(TlsTransport&&) = delete;
	TlsTransport& operator=(TlsTransport&&) = delete;
	~TlsTransport() override = default;

	Awaitable<Result<void>> Handshake();
};

} // namespace network

#endif // NETWORK_TLS_TRANSPORT_H
