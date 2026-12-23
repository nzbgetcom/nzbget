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

#ifndef NETWORK_NNTP_STATUS_LINE_H
#define NETWORK_NNTP_STATUS_LINE_H

#include <optional>
#include <string_view>

namespace network::nntp
{

/// Parsed "ddd text" status line (RFC 3977 3.2). The text view points into the input line.
struct StatusLine
{
	std::string_view text;
	int code = 0;
};

std::optional<StatusLine> ParseStatusLine(std::string_view line) noexcept;

/// True if the echoed id equals @p expectedId octet for octet, ignoring the angle brackets; true if the echo is absent.
bool MatchesEchoedMessageId(std::string_view statusText, std::string_view expectedId) noexcept;

} // namespace network::nntp

#endif // NETWORK_NNTP_STATUS_LINE_H
