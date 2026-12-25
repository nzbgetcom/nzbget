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

#include "LineReader.h"
#include "Log.h"
#include "NntpClient.h"
#include "Reply.h"

#include <utility>

namespace network::nntp
{

namespace
{

// RFC 3977 3.2: a response line is at most 512 octets including its CRLF.
constexpr size_t MAX_STATUS_LENGTH = 510;
// RFC 3977 3.1: a command line is at most 512 octets including its CRLF.
constexpr size_t MAX_COMMAND_LENGTH = 512;
// RFC 3977 3.1: a command argument is at most 497 octets.
constexpr size_t MAX_ARGUMENT_LENGTH = 497;
constexpr std::string_view LINE_BREAKS_AND_NUL{"\r\n\0", 3};

/// Sent verbatim, so a line break or NUL would inject a command or end the line early. Other bytes pass through.
bool IsSafeArgument(std::string_view text) noexcept
{
	return text.size() <= MAX_ARGUMENT_LENGTH && text.find_first_of(LINE_BREAKS_AND_NUL) == std::string_view::npos;
}

bool IsSafeMessageId(std::string_view messageId) noexcept
{
	return !messageId.empty() && IsSafeArgument(messageId) && messageId.find(' ') == std::string_view::npos;
}

Result<void> CheckStatus(const StatusLine& status, std::initializer_list<int> expected)
{
	for (int code : expected)
	{
		if (status.code == code)
		{
			return Result<void>{};
		}
	}
	return status.code >= 400 ? ToNntpError(status.code) : Error::NntpUnexpectedResponse;
}

} // namespace

NntpClient::NntpClient(std::shared_ptr<Transport> transport) noexcept : m_transport(std::move(transport)) {}

Awaitable<Result<StatusLine>> NntpClient::ReadReply()
{
	auto reply = co_await ReadStatus();
	if (reply.has_error())
	{
		co_return reply.error();
	}
	co_return reply.value().status;
}

Awaitable<Result<StatusLine>> NntpClient::Command(std::string_view verb, std::string_view argument)
{
	co_return co_await Exchange({verb, argument});
}

Awaitable<Result<void>> NntpClient::JoinGroup(std::string_view group)
{
	auto status = co_await Exchange({"GROUP ", group});
	if (status.has_error())
	{
		co_return status.error();
	}
	co_return CheckStatus(status.value(), {211});
}

Awaitable<Result<void>> NntpClient::SendBodyBatch(std::span<const std::string_view> messageIds, BodyCommand command)
{
	if (m_broken || m_bodyOpen)
	{
		co_return Error::InvalidState;
	}
	if (messageIds.empty())
	{
		co_return Result<void>{};
	}
	for (std::string_view messageId : messageIds)
	{
		if (!IsSafeMessageId(messageId))
		{
			co_return Error::ProtocolViolation;
		}
	}

	m_writeBuffer.clear();
	for (std::string_view messageId : messageIds)
	{
		m_writeBuffer += command == BodyCommand::Article ? "ARTICLE " : "BODY ";
		m_writeBuffer += messageId;
		m_writeBuffer += "\r\n";
	}

	auto sent = co_await m_transport->Send(asio::buffer(m_writeBuffer));
	if (sent.has_error())
	{
		m_broken = true;
		co_return sent.error();
	}
	co_return Result<void>{};
}

Awaitable<Result<void>> NntpClient::ReadBodyStatus(std::string_view expectedMessageId, BodyCommand command)
{
	m_lastReply = {};
	if (m_broken || m_bodyOpen)
	{
		co_return Error::InvalidState;
	}

	auto status = co_await ReadStatus();
	if (status.has_error())
	{
		co_return status.error();
	}
	const StatusReply& reply = status.value();
	const int expectedCode = command == BodyCommand::Article ? 220 : 222;
	if (reply.status.code < 400 && reply.status.code != expectedCode)
	{
		// A 2xx/3xx answer may be followed by a body this client does not know how to skip.
		m_broken = true;
	}
	if (auto check = CheckStatus(reply.status, {expectedCode}); check.has_error())
	{
		m_lastReply = OwnReply(reply.status.code, reply.status.text);
		co_return check.error();
	}
	if (!MatchesEchoedMessageId(reply.status.text, expectedMessageId))
	{
		m_broken = true;
		co_return Error::ProtocolViolation;
	}

	m_bodyOpen = true;
	co_return Result<void>{};
}

Awaitable<Result<void>> NntpClient::Fill()
{
	if (m_broken || !m_bodyOpen)
	{
		co_return Error::InvalidState;
	}

	const size_t before = m_buffer.TotalReceived();
	auto read = co_await ReadMore(*m_transport, m_buffer);
	NotifyReceived(before);
	if (read.has_error())
	{
		m_broken = true;
	}
	co_return read;
}

void NntpClient::FinishBody() noexcept { m_bodyOpen = false; }

Awaitable<Result<void>> NntpClient::Quit()
{
	auto status = co_await Exchange({"QUIT"});
	m_broken = true;
	if (status.has_error())
	{
		co_return status.error();
	}
	co_return CheckStatus(status.value(), {205});
}

void NntpClient::Abort() noexcept { m_transport->Cancel(); }

Awaitable<Result<StatusLine>> NntpClient::Exchange(std::initializer_list<std::string_view> parts)
{
	// Unlike SendBodyBatch, these commands are never pipelined: an open body's unread bytes
	// would be misread as the next status line.
	if (m_broken || m_bodyOpen)
	{
		co_return Error::InvalidState;
	}
	for (std::string_view part : parts)
	{
		if (!IsSafeArgument(part))
		{
			co_return Error::ProtocolViolation;
		}
	}

	m_writeBuffer.clear();
	for (std::string_view part : parts)
	{
		m_writeBuffer += part;
	}
	m_writeBuffer += "\r\n";
	if (m_writeBuffer.size() > MAX_COMMAND_LENGTH)
	{
		co_return Error::ProtocolViolation;
	}

	auto sent = co_await m_transport->Send(asio::buffer(m_writeBuffer));
	if (sent.has_error())
	{
		m_broken = true;
		co_return sent.error();
	}
	auto reply = co_await ReadStatus();
	if (reply.has_error())
	{
		co_return reply.error();
	}
	co_return reply.value().status;
}

bool NntpClient::LostBeforeReply(Error error) const noexcept
{
	// A reply is consumed only as whole lines, so an empty buffer means no byte of the pending reply arrived.
	return error == Error::ConnectionLost && m_buffer.InputEmpty();
}

Awaitable<Result<NntpClient::StatusReply>> NntpClient::ReadStatus()
{
	if (m_broken)
	{
		co_return Error::InvalidState;
	}

	const size_t before = m_buffer.TotalReceived();
	auto line = co_await ReadLine(*m_transport, m_buffer, MAX_STATUS_LENGTH);
	NotifyReceived(before);
	if (line.has_error())
	{
		m_broken = true;
		co_return line.error();
	}
	auto status = ParseStatusLine(line.value().line);
	if (!status)
	{
		m_broken = true;
		co_return Error::ProtocolViolation;
	}
	co_return StatusReply{*status};
}

void NntpClient::NotifyReceived(size_t before)
{
	const size_t bytes = m_buffer.TotalReceived() - before;
	if (bytes > 0 && m_onReceived)
	{
		m_onReceived(bytes);
	}
}

} // namespace network::nntp
