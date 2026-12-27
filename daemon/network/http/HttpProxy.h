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

#ifndef NETWORK_HTTP_PROXY_H
#define NETWORK_HTTP_PROXY_H

#include <string>
#include <string_view>

#include "Error.h"
#include "StreamConnector.h"
#include "Url.h"

namespace network::http
{

/** Outbound HTTP/HTTPS forward-proxy settings for HttpClient. */
struct ProxyConfig
{
	std::string host;
	int port{8080};
	std::string username;
	std::string password;
	std::string bypass;

	bool Enabled() const noexcept;
	bool HasValidPort() const noexcept { return port >= 1 && port <= 65535; }
	/** Trimmed host with optional surrounding IPv6 brackets removed. */
	std::string NormalizedHost() const;
};

/** Returns "Basic <base64>" when username or password is set, or an empty string otherwise. */
std::string EncodeProxyBasicAuth(std::string_view username, std::string_view password);

/**
 * Pure string/CIDR bypass check with no DNS resolution.
 * Supports comma/semicolon-separated exact hosts, literal IPv4/IPv6 addresses,
 * ".domain" suffixes, "*.domain" wildcards, and IPv4/IPv6 CIDR networks.
 */
bool IsProxyBypassed(std::string_view targetHost, std::string_view bypassList);

/** Authority with explicit port for CONNECT ("host:port" or "[ipv6]:port"). */
std::string FormatConnectAuthority(const Url& url);

/** Absolute-form request target for plain HTTP proxy requests ("http://host[:port]/path"). */
std::string FormatProxyRequestTarget(const Url& url);

/** Formats an HTTP/1.1 CONNECT request for tunneling an HTTPS target through @p proxy. */
std::string BuildConnectRequest(const Url& url, std::string_view userAgent, const ProxyConfig& proxy);

/** Parses the HTTP/1.x status code from a CONNECT response head. */
Result<unsigned> ParseConnectResponseStatus(std::string_view head);

/**
 * Connects a TCP stream to an HTTP proxy endpoint and establishes an HTTP CONNECT tunnel
 * to @p target without consuming bytes beyond the CONNECT response header terminator.
 */
class HttpProxyTunnelConnector final : public StreamConnector
{
public:
	HttpProxyTunnelConnector(Url target, std::string userAgent, ProxyConfig proxy);

	Awaitable<Result<std::shared_ptr<Transport>>> Connect(
		Executor executor, tcp::endpoint endpoint, Options options) override;

private:
	Url m_target;
	std::string m_userAgent;
	ProxyConfig m_proxy;
};

} // namespace network::http

#endif // NETWORK_HTTP_PROXY_H
