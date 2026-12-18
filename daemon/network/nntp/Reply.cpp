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

// Codes are not diagnostic: 481 and 482 also carry authentication refusals, so the text decides. The phrases are the
// capacity refusals real providers send; source-IP limits ("simultaneous IP addresses") are not in the list.
bool IsConnectionLimitReply(const ServerReply& reply)
{
	if (reply.code != 481 && reply.code != 482 && reply.code != 502)
	{
		return false;
	}
	std::string text = reply.text;
	std::ranges::transform(text, text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	static constexpr std::string_view PHRASES[] = {
		"connection limit", "too many connection", "too many session", "session limit", "concurrent connection",
		"maximum connections", "max connections", "connections per user", "number of connections",
	};
	return std::ranges::any_of(PHRASES, [&text](std::string_view phrase) { return text.find(phrase) != std::string::npos; });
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
			return Error::NntpArticleNotFound;
		case 480:
			return Error::NntpAuthRequired;
		case 481:
		case 482:
			return Error::NntpAuthRejected;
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
