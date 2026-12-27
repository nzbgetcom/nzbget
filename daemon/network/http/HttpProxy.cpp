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

#include "HttpProxy.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <format>
#include <optional>
#include <tuple>
#include <utility>

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/cancel_after.hpp>
#include <boost/asio/cancellation_type.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/read.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/write.hpp>

#include "TcpTransport.h"
#include "Util.h"

namespace network::http
{

namespace
{

constexpr size_t MAX_CONNECT_HEADER_SIZE = size_t{16} * 1024;
constexpr int MAX_INTERIM_RESPONSES = 4;

using Deadline = std::optional<std::chrono::steady_clock::time_point>;

std::string_view TrimAsciiWhitespace(std::string_view value) noexcept
{
	const auto first = value.find_first_not_of(" \t\r\n");
	if (first == std::string_view::npos)
	{
		return {};
	}
	const auto last = value.find_last_not_of(" \t\r\n");
	return value.substr(first, last - first + 1);
}

std::string_view StripBrackets(std::string_view host) noexcept
{
	if (host.size() >= 2 && host.front() == '[' && host.back() == ']')
	{
		return host.substr(1, host.size() - 2);
	}
	return host;
}

std::string Base64Encode(std::string_view input)
{
	static constexpr char ALPHABET[] =
		"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

	std::string output;
	output.reserve(((input.size() + 2) / 3) * 4);

	for (size_t i = 0; i < input.size(); i += 3)
	{
		unsigned int value = static_cast<unsigned char>(input[i]) << 16;
		const bool hasSecond = i + 1 < input.size();
		const bool hasThird = i + 2 < input.size();
		if (hasSecond)
		{
			value |= static_cast<unsigned char>(input[i + 1]) << 8;
		}
		if (hasThird)
		{
			value |= static_cast<unsigned char>(input[i + 2]);
		}

		output.push_back(ALPHABET[(value >> 18) & 0x3f]);
		output.push_back(ALPHABET[(value >> 12) & 0x3f]);
		output.push_back(hasSecond ? ALPHABET[(value >> 6) & 0x3f] : '=');
		output.push_back(hasThird ? ALPHABET[value & 0x3f] : '=');
	}

	return output;
}

bool ParseIpv4Address(std::string_view value, uint32_t& address) noexcept
{
	address = 0;
	size_t pos = 0;

	for (int part = 0; part < 4; ++part)
	{
		if (pos >= value.size())
		{
			return false;
		}

		unsigned int octet = 0;
		int digits = 0;
		while (pos < value.size() && value[pos] >= '0' && value[pos] <= '9')
		{
			octet = octet * 10 + static_cast<unsigned int>(value[pos] - '0');
			if (octet > 255)
			{
				return false;
			}
			++pos;
			++digits;
		}

		if (digits == 0)
		{
			return false;
		}

		address = (address << 8) | octet;
		if (part < 3)
		{
			if (pos >= value.size() || value[pos] != '.')
			{
				return false;
			}
			++pos;
		}
	}

	return pos == value.size();
}

bool ParsePrefixLength(std::string_view value, unsigned int maxPrefix, unsigned int& prefix) noexcept
{
	if (value.empty())
	{
		return false;
	}

	unsigned int parsed = 0;
	for (char ch : value)
	{
		if (ch < '0' || ch > '9')
		{
			return false;
		}
		parsed = parsed * 10 + static_cast<unsigned int>(ch - '0');
		if (parsed > maxPrefix)
		{
			return false;
		}
	}

	prefix = parsed;
	return true;
}

bool MatchesIpv4Cidr(std::string_view host, std::string_view network, std::string_view prefixText) noexcept
{
	uint32_t hostAddr = 0;
	uint32_t netAddr = 0;
	unsigned int prefix = 0;
	if (!ParseIpv4Address(host, hostAddr) ||
		!ParseIpv4Address(network, netAddr) ||
		!ParsePrefixLength(prefixText, 32, prefix))
	{
		return false;
	}

	const uint32_t mask = prefix == 0 ? 0u : (0xffffffffu << (32 - prefix));
	return (hostAddr & mask) == (netAddr & mask);
}

bool MatchesIpv6Cidr(std::string_view host, std::string_view network, std::string_view prefixText) noexcept
{
	unsigned int prefix = 0;
	if (!ParsePrefixLength(prefixText, 128, prefix))
	{
		return false;
	}

	ErrorCode hostEc;
	const auto hostAddr = asio::ip::make_address_v6(StripBrackets(host), hostEc);
	if (hostEc)
	{
		return false;
	}

	ErrorCode netEc;
	const auto netAddr = asio::ip::make_address_v6(StripBrackets(network), netEc);
	if (netEc)
	{
		return false;
	}

	const auto hostBytes = hostAddr.to_bytes();
	const auto netBytes = netAddr.to_bytes();
	const unsigned int fullBytes = prefix / 8;
	const unsigned int remBits = prefix % 8;

	for (unsigned int i = 0; i < fullBytes; ++i)
	{
		if (hostBytes[i] != netBytes[i])
		{
			return false;
		}
	}

	if (remBits > 0)
	{
		const auto mask = static_cast<uint8_t>(0xffu << (8 - remBits));
		if ((hostBytes[fullBytes] & mask) != (netBytes[fullBytes] & mask))
		{
			return false;
		}
	}

	return true;
}

bool MatchesCidr(std::string_view host, std::string_view rule) noexcept
{
	const auto slash = rule.find('/');
	if (slash == std::string_view::npos || rule.find('/', slash + 1) != std::string_view::npos)
	{
		return false;
	}

	const auto network = rule.substr(0, slash);
	const auto prefixText = rule.substr(slash + 1);
	if (network.find(':') != std::string_view::npos)
	{
		return MatchesIpv6Cidr(host, network, prefixText);
	}
	return MatchesIpv4Cidr(host, network, prefixText);
}

bool EndsWithNoCase(std::string_view value, std::string_view suffix) noexcept
{
	return value.size() >= suffix.size() &&
		Util::StrCaseCmp(value.substr(value.size() - suffix.size()), suffix);
}

bool MatchesProxyBypassRule(std::string_view host, std::string_view rule) noexcept
{
	if (host.empty() || rule.empty())
	{
		return false;
	}

	if (rule.find('/') != std::string_view::npos)
	{
		return MatchesCidr(host, rule);
	}

	const auto cleanRule = StripBrackets(rule);
	if (Util::StrCaseCmp(host, cleanRule))
	{
		return true;
	}

	// Normalize literal IPv6 addresses so e.g. "0:0:0:0:0:0:0:1" matches "::1".
	if (host.find(':') != std::string_view::npos && cleanRule.find(':') != std::string_view::npos)
	{
		ErrorCode hostEc;
		ErrorCode ruleEc;
		const auto hostAddr = asio::ip::make_address_v6(host, hostEc);
		const auto ruleAddr = asio::ip::make_address_v6(cleanRule, ruleEc);
		if (!hostEc && !ruleEc && hostAddr == ruleAddr)
		{
			return true;
		}
	}

	if (cleanRule.size() > 2 && cleanRule[0] == '*' && cleanRule[1] == '.')
	{
		const auto suffix = cleanRule.substr(1);
		return host.size() > suffix.size() && EndsWithNoCase(host, suffix);
	}

	if (cleanRule.size() > 1 && cleanRule[0] == '.')
	{
		return Util::StrCaseCmp(host, cleanRule.substr(1)) || EndsWithNoCase(host, cleanRule);
	}

	return false;
}

/// Returns remaining budget, or nullopt when the deadline has elapsed; no deadline yields a year.
std::optional<std::chrono::milliseconds> RemainingTimeout(Deadline deadline) noexcept
{
	if (!deadline)
	{
		return std::chrono::hours{24 * 365};
	}
	const auto remaining = *deadline - std::chrono::steady_clock::now();
	if (remaining <= std::chrono::steady_clock::duration::zero())
	{
		return std::nullopt;
	}
	return std::chrono::ceil<std::chrono::milliseconds>(remaining);
}

Awaitable<Error> ClassifySocketError(ErrorCode ec, bool isConnect = false)
{
	if ((co_await asio::this_coro::cancellation_state).cancelled() != asio::cancellation_type::none)
	{
		co_return Error::Canceled;
	}
	if (ec == asio::error::operation_aborted)
	{
		co_return Error::Timeout;
	}
	const Error mapped = FromAsio(ec);
	if (isConnect && mapped == Error::Timeout)
	{
		co_return Error::ConnectFailed;
	}
	co_return mapped;
}

/** Reads one HTTP response head up to and including "\r\n\r\n" without consuming any byte past it. */
Awaitable<Result<std::string>> ReadConnectHead(tcp::socket& socket, Deadline deadline)
{
	std::string head;
	std::array<char, 4096> peekBuf{};

	for (;;)
	{
		const auto remaining = RemainingTimeout(deadline);
		if (!remaining)
		{
			co_return Error::Timeout;
		}

		auto [waitEc] = co_await socket.async_wait(
			tcp::socket::wait_read,
			asio::cancel_after(*remaining, asio::as_tuple(asio::use_awaitable)));
		if (waitEc)
		{
			co_return co_await ClassifySocketError(waitEc);
		}

		ErrorCode peekEc;
		const size_t peeked = socket.receive(asio::buffer(peekBuf), tcp::socket::message_peek, peekEc);
		if (peekEc == asio::error::would_block || peekEc == asio::error::try_again)
		{
			continue;
		}
		if (peekEc)
		{
			co_return FromAsio(peekEc);
		}
		if (peeked == 0)
		{
			co_return Error::ConnectionLost;
		}

		const size_t prevSize = head.size();
		const size_t overlap = std::min<size_t>(prevSize, 3);
		std::string window;
		window.reserve(overlap + peeked);
		window.append(head, prevSize - overlap, overlap);
		window.append(peekBuf.data(), peeked);

		const size_t endInWindow = window.find("\r\n\r\n");
		const bool found = endInWindow != std::string::npos;
		const size_t toConsume = found ? (endInWindow + 4 - overlap) : peeked;

		if (prevSize + toConsume > MAX_CONNECT_HEADER_SIZE)
		{
			co_return Error::MessageTooLarge;
		}

		const auto readRemaining = RemainingTimeout(deadline);
		if (!readRemaining)
		{
			co_return Error::Timeout;
		}

		head.resize(prevSize + toConsume);
		auto [readEc, readBytes] = co_await asio::async_read(
			socket,
			asio::buffer(head.data() + prevSize, toConsume),
			asio::cancel_after(*readRemaining, asio::as_tuple(asio::use_awaitable)));
		if (readEc)
		{
			co_return co_await ClassifySocketError(readEc);
		}
		if (readBytes != toConsume)
		{
			co_return Error::ConnectionLost;
		}

		if (found)
		{
			co_return head;
		}
	}
}

void ForceClose(tcp::socket& socket) noexcept
{
	if (socket.is_open())
	{
		ErrorCode ec;
		std::ignore = socket.shutdown(tcp::socket::shutdown_both, ec);
		std::ignore = socket.close(ec);
	}
}

} // namespace

bool ProxyConfig::Enabled() const noexcept
{
	return !TrimAsciiWhitespace(host).empty();
}

std::string ProxyConfig::NormalizedHost() const
{
	return std::string(StripBrackets(TrimAsciiWhitespace(host)));
}

std::string EncodeProxyBasicAuth(std::string_view username, std::string_view password)
{
	if (username.empty() && password.empty())
	{
		return {};
	}

	std::string credentials;
	credentials.reserve(username.size() + 1 + password.size());
	credentials.append(username);
	credentials.push_back(':');
	credentials.append(password);
	return "Basic " + Base64Encode(credentials);
}

bool IsProxyBypassed(std::string_view targetHost, std::string_view bypassList)
{
	const auto cleanHost = StripBrackets(TrimAsciiWhitespace(targetHost));
	if (cleanHost.empty() || bypassList.empty())
	{
		return false;
	}

	size_t start = 0;
	while (start <= bypassList.size())
	{
		const size_t end = bypassList.find_first_of(",;", start);
		const auto token = end == std::string_view::npos
			? bypassList.substr(start)
			: bypassList.substr(start, end - start);
		const auto rule = TrimAsciiWhitespace(token);
		if (!rule.empty() && MatchesProxyBypassRule(cleanHost, rule))
		{
			return true;
		}

		if (end == std::string_view::npos)
		{
			break;
		}
		start = end + 1;
	}

	return false;
}

std::string FormatConnectAuthority(const Url& url)
{
	if (url.host.find(':') != std::string::npos)
	{
		return std::format("[{}]:{}", url.host, url.port);
	}
	return std::format("{}:{}", url.host, url.port);
}

std::string FormatProxyRequestTarget(const Url& url)
{
	return std::format("http://{}{}", url.HostHeader(), url.target);
}

std::string BuildConnectRequest(const Url& url, std::string_view userAgent, const ProxyConfig& proxy)
{
	const std::string authority = FormatConnectAuthority(url);
	std::string request = std::format(
		"CONNECT {} HTTP/1.1\r\n"
		"Host: {}\r\n"
		"User-Agent: {}\r\n",
		authority, authority, userAgent);

	if (const std::string auth = EncodeProxyBasicAuth(proxy.username, proxy.password); !auth.empty())
	{
		request += "Proxy-Authorization: ";
		request += auth;
		request += "\r\n";
	}

	request += "\r\n";
	return request;
}

Result<unsigned> ParseConnectResponseStatus(std::string_view head)
{
	const auto lineEnd = head.find("\r\n");
	const auto statusLine = head.substr(0, lineEnd);
	if (!statusLine.starts_with("HTTP/1.") || statusLine.size() < 12 || statusLine[8] != ' ')
	{
		return Error::ProtocolViolation;
	}
	if (statusLine[7] != '0' && statusLine[7] != '1')
	{
		return Error::ProtocolViolation;
	}
	if (statusLine.size() > 12 && statusLine[12] != ' ')
	{
		return Error::ProtocolViolation;
	}

	unsigned status = 0;
	const auto codeText = statusLine.substr(9, 3);
	const auto [end, ec] = std::from_chars(codeText.data(), codeText.data() + codeText.size(), status);
	if (ec != std::errc{} || end != codeText.data() + codeText.size())
	{
		return Error::ProtocolViolation;
	}
	return status;
}

HttpProxyTunnelConnector::HttpProxyTunnelConnector(Url target, std::string userAgent, ProxyConfig proxy)
	: m_target{std::move(target)}
	, m_userAgent{std::move(userAgent)}
	, m_proxy{std::move(proxy)}
{
}

Awaitable<Result<std::shared_ptr<Transport>>> HttpProxyTunnelConnector::Connect(
	Executor executor, tcp::endpoint endpoint, Options options)
{
	const Deadline deadline = options.connectTimeout > std::chrono::milliseconds::zero()
		? Deadline{std::chrono::steady_clock::now() + options.connectTimeout}
		: std::nullopt;

	tcp::socket socket{executor};
	ErrorCode ec;
	std::ignore = socket.open(endpoint.protocol(), ec);
	if (!ec) std::ignore = socket.set_option(tcp::no_delay(options.tcpNoDelay), ec);
	if (!ec && options.tcpKeepAlive)
	{
		std::ignore = socket.set_option(asio::socket_base::keep_alive(true), ec);
	}
	if (!ec && options.receiveBufferSize > 0)
	{
		std::ignore = socket.set_option(asio::socket_base::receive_buffer_size(options.receiveBufferSize), ec);
	}
	if (!ec && options.sendBufferSize > 0)
	{
		std::ignore = socket.set_option(asio::socket_base::send_buffer_size(options.sendBufferSize), ec);
	}
	if (ec)
	{
		ForceClose(socket);
		co_return FromAsio(ec);
	}

	const auto connectRemaining = RemainingTimeout(deadline);
	if (!connectRemaining)
	{
		ForceClose(socket);
		co_return Error::Timeout;
	}

	auto [connectEc] = co_await socket.async_connect(
		endpoint,
		asio::cancel_after(*connectRemaining, asio::as_tuple(asio::use_awaitable)));
	if (connectEc)
	{
		ForceClose(socket);
		co_return co_await ClassifySocketError(connectEc, true);
	}

	std::ignore = socket.non_blocking(true, ec);
	if (ec)
	{
		ForceClose(socket);
		co_return FromAsio(ec);
	}

	const std::string connectRequest = BuildConnectRequest(m_target, m_userAgent, m_proxy);
	const auto writeRemaining = RemainingTimeout(deadline);
	if (!writeRemaining)
	{
		ForceClose(socket);
		co_return Error::Timeout;
	}

	auto [writeEc, written] = co_await asio::async_write(
		socket,
		asio::buffer(connectRequest),
		asio::cancel_after(*writeRemaining, asio::as_tuple(asio::use_awaitable)));
	if (writeEc)
	{
		ForceClose(socket);
		co_return co_await ClassifySocketError(writeEc);
	}
	if (written != connectRequest.size())
	{
		ForceClose(socket);
		co_return Error::ConnectionLost;
	}

	unsigned status = 0;
	for (int interim = 0;; ++interim)
	{
		auto head = co_await ReadConnectHead(socket, deadline);
		if (head.has_error())
		{
			ForceClose(socket);
			co_return head.error();
		}

		auto parsed = ParseConnectResponseStatus(head.value());
		if (parsed.has_error())
		{
			ForceClose(socket);
			co_return parsed.error();
		}

		status = parsed.value();
		if (status >= 100 && status < 200 && status != 101)
		{
			if (interim >= MAX_INTERIM_RESPONSES)
			{
				ForceClose(socket);
				co_return Error::ProtocolViolation;
			}
			continue;
		}
		break;
	}

	if (status < 200 || status >= 300)
	{
		ForceClose(socket);
		const Error mapped = FromHttpStatus(status);
		co_return mapped == Error::None ? Error::HttpUnexpectedResponse : mapped;
	}

	co_return std::shared_ptr<Transport>(
		std::make_shared<TcpTransport>(executor, std::move(options), std::move(socket)));
}

} // namespace network::http
