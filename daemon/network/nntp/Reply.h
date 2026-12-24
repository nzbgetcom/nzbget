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

#ifndef NETWORK_NNTP_REPLY_H
#define NETWORK_NNTP_REPLY_H

#include <string>
#include <string_view>

#include "Error.h"
#include "StatusLine.h"

namespace network::nntp
{

/// Server reply; @c text is a view into the input line.
struct Reply
{
	int code{0};
	Error error{Error::None};
	std::string_view text;

};

/// Maps a status code to an error. The server text never changes the result.
Error ToNntpError(int code) noexcept;

Reply Classify(const StatusLine& status) noexcept;

/// Owned copy of a server reply, for records that outlive the input line. Build it only through OwnReply, which
/// cleans and caps the server's text.
struct ServerReply
{
	int code{0};
	std::string text;
};

/// Copies a server reply, cleaning and capping its text: the server's answer is untrusted.
ServerReply OwnReply(int code, std::string_view text);

/// True when a session failed because of the server or the line, so no article behind it is at fault: the connection
/// was lost or timed out, the server ended the session or it asked for credentials.
bool IsServerFault(Error error) noexcept;

/// The server faults without an answer: it dropped the connection or stayed silent. After a login this may be because of
/// the article. All other faults are an answer about the session, for example a request for credentials.
bool IsSessionDrop(Error error) noexcept;

/// "CODE text" when the server sent both; otherwise the error's own text.
std::string ReplyDetail(const ServerReply& reply, Error error);
/// True when the server refused a session because the account is at its connection limit. Providers answer
/// 400, 481, 482 or 502 for it; source-IP limits do not count.
bool IsConnectionLimitReply(const ServerReply& reply);
/// True when a 500/502 refusal carries authentication-failure text.
bool IsLoginFailureReply(const ServerReply& reply);

/// Where a session failed. Filled by the layer that ran the step.
enum class Phase
{
	Connect,
	Greeting,
	Authorize,
	Probe
};

/// User-facing text in the established format, e.g.
/// "Authorization for test server (news.example.com) failed: 502 Authentication Failed".
/// Falls back to the error text when the server sent none. Control characters are
/// replaced and the text is capped, because the server's answer is untrusted.
std::string Describe(Phase phase, std::string_view name, std::string_view host, const Reply& reply);

} // namespace network::nntp

#endif // NETWORK_NNTP_REPLY_H
