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

#include "TlsTransport.h"

#include <boost/asio/ip/address.hpp>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <tuple>
#include <utility>

using namespace network;

namespace
{

bool SetPeerName(SSL* ssl, std::string_view host)
{
	X509_VERIFY_PARAM* param = SSL_get0_param(ssl);
	X509_VERIFY_PARAM_set_hostflags(param, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);

	ErrorCode ec;
	std::ignore = asio::ip::make_address(host, ec);
	if (!ec)
	{
		return X509_VERIFY_PARAM_set1_ip_asc(param, host.data()) == 1;
	}

	return X509_VERIFY_PARAM_set1_host(param, host.data(), host.size()) == 1;
}

}

TlsTransport::TlsTransport(Executor executor, Options options, std::shared_ptr<ssl::context> sslCtx, tcp::socket socket)
	: SocketTransport<ssl::stream<tcp::socket>>(
		executor, std::move(options), std::move(sslCtx), std::move(socket))
{
	m_state.store(State::Connecting, std::memory_order_release);
}

Awaitable<Result<void>> TlsTransport::Handshake()
{
	if (m_canceled.load(std::memory_order_acquire))
	{
		co_return Error::Canceled;
	}
	if (m_state.load(std::memory_order_acquire) != State::Connecting)
	{
		co_return Error::InvalidState;
	}

	auto self = shared_from_this();
	m_state.store(State::Handshaking, std::memory_order_release);

	SSL* ssl = m_stream.native_handle();

	if (m_options.releaseSslBuffers)
	{
		::SSL_set_mode(ssl, SSL_MODE_RELEASE_BUFFERS);
	}

	ErrorCode addressEc;
	std::ignore = asio::ip::make_address(m_options.host, addressEc);
	const bool isHostname = addressEc && !m_options.host.empty();
	if (m_options.enableSni && isHostname)
	{
		if (::SSL_set_tlsext_host_name(ssl, m_options.host.c_str()) != 1)
		{
			ForceCloseSocket();
			co_return Error::LocalFailure;
		}
	}

	if (m_options.verifyHostname && ::SSL_get_verify_mode(ssl) != SSL_VERIFY_NONE
		&& (m_options.host.empty() || !SetPeerName(ssl, m_options.host)))
	{
		ForceCloseSocket();
		co_return Error::ServerNameFailed;
	}

	ArmTimer(m_connectTimer, m_options.connectTimeout);

	ErrorCode ec;
	std::tie(ec) = co_await m_stream.async_handshake(
		ssl::stream_base::client, asio::as_tuple(asio::use_awaitable));
	DisarmTimer(m_connectTimer);

	if (ec)
	{
		ForceCloseSocket();
		if (m_canceled.load(std::memory_order_acquire)) co_return Error::Canceled;
		if (m_connectTimer.timedOut) co_return Error::Timeout;
		if (::SSL_get_verify_mode(ssl) != SSL_VERIFY_NONE && ::SSL_get_verify_result(ssl) != X509_V_OK)
		{
			co_return Error::TlsVerifyFailed;
		}
		co_return FromAsio(ec);
	}

	// With SSL_VERIFY_NONE the handshake succeeds and the failure is only recorded in the result.
	if (::SSL_get_verify_mode(ssl) != SSL_VERIFY_NONE && ::SSL_get_verify_result(ssl) != X509_V_OK)
	{
		ForceCloseSocket();
		co_return Error::TlsVerifyFailed;
	}

	if (m_canceled.load(std::memory_order_acquire))
	{
		CloseNow();
		co_return Error::Canceled;
	}

	m_state.store(State::Connected, std::memory_order_release);
	co_return Result<void>{};
}
