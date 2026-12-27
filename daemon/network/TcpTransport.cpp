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

#include "nzbget.h"

#include "TcpTransport.h"

#include <tuple>
#include <utility>

using namespace network;

TcpTransport::TcpTransport(Executor executor, Options options)
	: SocketTransport<tcp::socket>(executor, std::move(options))
{
}

TcpTransport::TcpTransport(Executor executor, Options options, tcp::socket connectedSocket)
	: SocketTransport<tcp::socket>(executor, std::move(options), std::move(connectedSocket))
	, m_connectStarted{true}
{
	m_state.store(m_stream.is_open() ? State::Connected : State::Disconnected, std::memory_order_release);
}

Awaitable<Result<void>> TcpTransport::Connect(tcp::endpoint endpoint)
{
	if (m_canceled.load(std::memory_order_acquire))
	{
		co_return Error::Canceled;
	}
	if (m_connectStarted)
	{
		co_return Error::InvalidState;
	}
	m_connectStarted = true;

	auto self = shared_from_this();

	m_state.store(State::Connecting, std::memory_order_release);

	auto& socket = GetRawSocket();
	ErrorCode ec;
	std::ignore = socket.open(endpoint.protocol(), ec);
	if (!ec) std::ignore = socket.set_option(tcp::no_delay(m_options.tcpNoDelay), ec);
	if (!ec && m_options.tcpKeepAlive)
	{
		std::ignore = socket.set_option(asio::socket_base::keep_alive(true), ec);
	}
	if (!ec && m_options.receiveBufferSize > 0)
	{
		std::ignore = socket.set_option(
			asio::socket_base::receive_buffer_size(m_options.receiveBufferSize), ec);
	}
	if (!ec && m_options.sendBufferSize > 0)
	{
		std::ignore = socket.set_option(
			asio::socket_base::send_buffer_size(m_options.sendBufferSize), ec);
	}

	if (!ec)
	{
		ArmTimer(m_connectTimer, m_options.connectTimeout);
		std::tie(ec) = co_await socket.async_connect(
			endpoint, asio::as_tuple(asio::use_awaitable));
		DisarmTimer(m_connectTimer);
	}

	if (ec)
	{
		ForceCloseSocket();
		if (m_canceled.load(std::memory_order_acquire)) co_return Error::Canceled;
		if (m_connectTimer.timedOut) co_return Error::Timeout;
		const Error error = FromAsio(ec);
		// An OS-level timeout means the endpoint did not answer; the configured timeout is handled above.
		co_return error == Error::Timeout ? Error::ConnectFailed : error;
	}

	if (m_canceled.load(std::memory_order_acquire))
	{
		CloseNow();
		co_return Error::Canceled;
	}

	m_state.store(State::Connected, std::memory_order_release);
	co_return Result<void>{};
}

std::optional<tcp::socket> TcpTransport::ReleaseSocket()
{
	if (m_released || m_ioStarted || m_state.load(std::memory_order_acquire) != State::Connected
		|| !m_stream.is_open())
	{
		return std::nullopt;
	}

	DisarmTimer(m_connectTimer);
	DisarmReadWatch();
	DisarmTimer(m_writeTimer);
	m_released = true;
	m_state.store(State::Disconnected, std::memory_order_release);
	return std::move(m_stream);
}
