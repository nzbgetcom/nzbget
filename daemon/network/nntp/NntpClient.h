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

#ifndef NETWORK_NNTP_CLIENT_H
#define NETWORK_NNTP_CLIENT_H

#include <initializer_list>
#include <memory>
#include <span>
#include <string>
#include <string_view>

#include "Transport.h"
#include "ReadBuffer.h"
#include "Reply.h"
#include "StatusLine.h"

namespace network::nntp
{

/// The command that starts a pipelined article request: BODY answers 222, ARTICLE answers 220 with headers.
enum class BodyCommand
{
	Body,
	Article,
};

/// One NNTP protocol session on one connection. Thread-confined to the connection's
/// executor, except Abort(). Commands are sequential; only BODY requests are pipelined
/// (SendBodyBatch), and their responses are read back in order.
///
/// The client frames status lines only. Body bytes are raw and handed to the caller
/// through Pending(); the article decoder owns dot-stuffing and the terminator. All input
/// goes through one fixed-size ReadBuffer, so memory per session is bounded.
///
/// Any transport or framing error leaves the byte stream in an unknown position, so the
/// session is marked broken and refuses further operations. Destroy it to drop the
/// connection; do not destroy it while an operation is in flight.
///
/// Command arguments are sent as bytes; CR, LF and NUL are rejected.
///
/// Deviations from RFC 3977 (deliberate):
/// - Lines end with LF or CRLF; a bare LF is accepted.
/// - The 3.1.1 rules on multi-line blocks are not enforced here: body bytes are raw,
///   dot-stuffing stays with the decoder.
/// - Pipelining (RFC 3977 3.5) is used for BODY only; other commands are never pipelined.
class NntpClient final
{
public:
	explicit NntpClient(std::shared_ptr<Transport> transport) noexcept;
	NntpClient(const NntpClient&) = delete;
	NntpClient& operator=(const NntpClient&) = delete;
	NntpClient(NntpClient&&) = delete;
	NntpClient& operator=(NntpClient&&) = delete;

	/// Reads one status line, such as the greeting, without interpreting the code.
	Awaitable<Result<StatusLine>> ReadReply();
	/// Sends one command and returns its status line. Commands are never pipelined.
	Awaitable<Result<StatusLine>> Command(std::string_view verb, std::string_view argument);
	Awaitable<Result<void>> JoinGroup(std::string_view group);

	/// Sends one BODY (or ARTICLE) request per id in a single write. Each id is sent as stored, angle brackets
	/// included.
	Awaitable<Result<void>> SendBodyBatch(std::span<const std::string_view> messageIds,
										  BodyCommand command = BodyCommand::Body);
	/// Reads the status of the next pipelined response, which must echo @p expectedMessageId. Opens the body.
	Awaitable<Result<void>> ReadBodyStatus(std::string_view expectedMessageId, BodyCommand command = BodyCommand::Body);
	/// The answer that made the last ReadBodyStatus fail; empty when that failure carried no answer.
	const ServerReply& LastReply() const noexcept { return m_lastReply; }
	/// True when the connection was lost before the server sent any byte of the reply being read.
	bool LostBeforeReply(Error error) const noexcept;
	/// The read buffer the body loop decodes from. Spans from it are valid until the next Fill().
	ReadBuffer& Buffer() noexcept { return m_buffer; }
	/// Reads more input into the buffer. ProtocolViolation when the buffer is full; ConnectionLost on EOF.
	Awaitable<Result<void>> Fill();
	/// Ends the body. Call only after the decoder has consumed the terminator.
	void FinishBody() noexcept;

	/// Ends the session; the client is unusable afterwards.
	Awaitable<Result<void>> Quit();

	/// Cancels the connection from any thread; in-flight operations fail.
	void Abort() noexcept;
	/// Bounds later reads by an absolute time (see Transport::SetReadCap). Call on the connection's executor.
	void SetReadCap(std::optional<std::chrono::steady_clock::time_point> cap) { m_transport->SetReadCap(cap); }

private:
	Awaitable<Result<StatusLine>> Exchange(std::initializer_list<std::string_view> parts);
	Awaitable<Result<StatusLine>> ReadStatus();

	std::shared_ptr<Transport> m_transport;
	ReadBuffer m_buffer;
	std::string m_writeBuffer;
	bool m_broken{false};
	ServerReply m_lastReply;
	bool m_bodyOpen{false};
};

} // namespace network::nntp

#endif
