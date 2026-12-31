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

#include <algorithm>
#include <cctype>
#include <string>
#include <string_view>

#include "Reply.h"

namespace network::nntp
{

namespace
{

constexpr size_t MAX_DETAIL_LENGTH = 128;

std::string Lower(std::string_view text)
{
	std::string lower(text);
	std::ranges::transform(lower, lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	return lower;
}

template <size_t N>
bool ContainsAny(std::string_view text, const std::string_view (&needles)[N])
{
	for (std::string_view needle : needles)
	{
		if (text.find(needle) != std::string_view::npos)
		{
			return true;
		}
	}
	return false;
}

std::string CleanText(std::string_view text)
{
	while (!text.empty() && (text.back() == '\r' || text.back() == '\n'))
	{
		text.remove_suffix(1);
	}
	if (text.size() > MAX_DETAIL_LENGTH)
	{
		text = text.substr(0, MAX_DETAIL_LENGTH);
	}
	std::string cleaned(text);
	for (char& c : cleaned)
	{
		if (static_cast<unsigned char>(c) < 0x20 || c == 0x7F)
		{
			c = ' ';
		}
	}
	return cleaned;
}

} // namespace

// Providers answer 400/481/482/502 for connection limits. Require a connection term and a limit term, and
// exclude source-IP, quota and transfer limits.
bool IsServerFault(Error error) noexcept
{
	return error == Error::ConnectionLost || error == Error::Timeout || error == Error::NntpServiceUnavailable ||
		error == Error::NntpAuthRequired || error == Error::NntpAuthRejected || error == Error::NntpAuthOutOfSequence;
}

bool IsSessionDrop(Error error) noexcept { return error == Error::ConnectionLost || error == Error::Timeout; }

bool IsConnectionLimitReply(const ServerReply& reply)
{
	if (reply.code != 400 && reply.code != 481 && reply.code != 482 && reply.code != 502)
	{
		return false;
	}
	const std::string text = Lower(reply.text);
	static constexpr std::string_view EXCLUDED[] = {
		"simultaneous ip", "multiple ip", "different ip", "ip address", "source ip", "quota", "download", "byte",
	};
	if (ContainsAny(text, EXCLUDED))
	{
		return false;
	}
	static constexpr std::string_view PHRASES[] = {
		"connections per user", "connections per account", "number of connections",
	};
	if (ContainsAny(text, PHRASES))
	{
		return true;
	}
	static constexpr std::string_view CONNECTION_TERMS[] = {"connection", "session", "thread"};
	static constexpr std::string_view LIMIT_TERMS[] = {"limit", "exceed", "too many", "max", "concurrent"};
	return ContainsAny(text, CONNECTION_TERMS) && ContainsAny(text, LIMIT_TERMS);
}

// 500/502 can be an authentication failure instead of unknown command or permission denial.
bool IsLoginFailureReply(const ServerReply& reply)
{
	if (reply.code != 500 && reply.code != 502)
	{
		return false;
	}
	static constexpr std::string_view CLUES[] = {
		"username", "password", "authen", "access denied", "invalid login", "invalid credentials", "invalid user",
		"invalid pass", "login fail",
	};
	return ContainsAny(Lower(reply.text), CLUES);
}

Error ToNntpError(int code) noexcept
{
	switch (code)
	{
		case 400:
		case 499:
		case 503:
			return Error::NntpServiceUnavailable;
		case 411:
			return Error::NntpNoSuchGroup;
		case 423:
		case 430:
		case 451: // provider convention for an article removed or missing (for example DMCA)
			return Error::NntpArticleNotFound;
		case 480:
			return Error::NntpAuthRequired;
		case 481:
		case 452: // RFC 2980 legacy AUTHINFO SIMPLE rejection; some servers reuse it for USER/PASS
			return Error::NntpAuthRejected;
		case 482:
			return Error::NntpAuthOutOfSequence;
		case 483:
			return Error::NntpEncryptionRequired;
		case 500:
			return Error::NntpUnknownCommand;
		case 501:
			return Error::NntpSyntaxError;
		case 502:
			return Error::NntpPermissionDenied;
		default:
			return code >= 400 ? Error::NntpUnexpectedResponse : Error::None;
	}
}

Reply Classify(const StatusLine& status) noexcept
{
	Reply reply;
	reply.code = status.code;
	reply.text = status.text;
	reply.error = ToNntpError(status.code);
	return reply;
}

ServerReply OwnReply(int code, std::string_view text)
{
	return ServerReply{code, CleanText(text)};
}

std::string ReplyDetail(const ServerReply& reply, Error error)
{
	if (reply.code != 0 && !reply.text.empty())
	{
		return std::to_string(reply.code) + " " + reply.text;
	}
	const std::string_view text = ToString(error == Error::None ? Error::Unknown : error);
	// Mapped errors already name their code; the generic one does not, so an unmapped code is added here.
	if (reply.code != 0 && error == Error::NntpUnexpectedResponse)
	{
		return std::to_string(reply.code) + " " + std::string(text);
	}
	return std::string(text);
}

std::string Describe(Phase phase, std::string_view name, std::string_view host, const Reply& reply)
{
	std::string_view action;
	switch (phase)
	{
		case Phase::Authorize:
			action = "Authorization for";
			break;
		case Phase::Probe:
			action = "Download from";
			break;
		case Phase::Connect:
		case Phase::Greeting:
			action = "Connection to";
			break;
	}

	std::string message;
	message.reserve(action.size() + name.size() + host.size() + MAX_DETAIL_LENGTH + 16);
	message.append(action);
	message.push_back(' ');
	message.append(name);
	message.append(" (");
	message.append(host);
	message.append(") failed: ");
	message.append(ReplyDetail(OwnReply(reply.code, reply.text), reply.error));
	return message;
}

} // namespace network::nntp
