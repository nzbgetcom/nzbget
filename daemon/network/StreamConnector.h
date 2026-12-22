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

#ifndef NETWORK_STREAM_CONNECTOR_H
#define NETWORK_STREAM_CONNECTOR_H

#include <memory>

#include "Network.h"

namespace network
{

class Transport;

/**
 * Composition seam below dialing: connects a raw byte stream to the target endpoint. TLS is applied afterwards by Dial.
 * A future proxy/SOCKS5 connector can return a transport whose socket reaches the target through the proxy.
 */
class StreamConnector
{
public:
	virtual ~StreamConnector() = default;
	virtual Awaitable<Result<std::shared_ptr<Transport>>> Connect(
		Executor executor, tcp::endpoint endpoint, Options options) = 0;
};

/// Connects a TcpTransport directly to the target endpoint.
class DirectStreamConnector final : public StreamConnector
{
public:
	Awaitable<Result<std::shared_ptr<Transport>>> Connect(
		Executor executor, tcp::endpoint endpoint, Options options) override;
};

}

#endif // NETWORK_STREAM_CONNECTOR_H
