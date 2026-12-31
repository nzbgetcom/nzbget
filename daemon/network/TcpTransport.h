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

#ifndef NETWORK_TCP_TRANSPORT_H
#define NETWORK_TCP_TRANSPORT_H

#include <optional>

#include "Network.h"
#include "SocketTransport.h"
#include "Transport.h"

namespace network
{

/**
 * Plain TCP transport. Thread-confined except Cancel(); owns a raw tcp::socket.
 */
class TcpTransport final : public SocketTransport<tcp::socket>
{
public:
	TcpTransport(Executor executor, Options options);
	TcpTransport(Executor executor, Options options, tcp::socket connectedSocket);
	TcpTransport(const TcpTransport&) = delete;
	TcpTransport& operator=(const TcpTransport&) = delete;
	TcpTransport(TcpTransport&&) = delete;
	TcpTransport& operator=(TcpTransport&&) = delete;
	~TcpTransport() override = default;

	/// Once per transport: a new connection takes a new one.
	Awaitable<Result<void>> Connect(tcp::endpoint endpoint);

	/// Transfers the connected, not-yet-used socket; nullopt when not allowed.
	std::optional<tcp::socket> ReleaseSocket() override;

private:
	bool m_connectStarted{false};
};

} // namespace network

#endif // NETWORK_TCP_TRANSPORT_H
