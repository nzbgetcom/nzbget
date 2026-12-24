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

#include "StatusLine.h"

namespace network::nntp
{

namespace
{

/// Not std::isdigit: it is undefined for negative char values, and reply text may hold 8-bit bytes.
bool IsDigit(char c) noexcept { return c >= '0' && c <= '9'; }

std::string_view StripAngleBrackets(std::string_view id) noexcept
{
	if (id.size() >= 2 && id.front() == '<' && id.back() == '>')
	{
		return id.substr(1, id.size() - 2);
	}
	return id;
}

std::string_view ExtractEchoedMessageId(std::string_view text) noexcept
{
	const size_t open = text.find('<');
	if (open == std::string_view::npos)
	{
		return {};
	}
	const size_t close = text.find('>', open + 1);
	if (close == std::string_view::npos)
	{
		return {};
	}
	return text.substr(open + 1, close - open - 1);
}

} // namespace

std::optional<StatusLine> ParseStatusLine(std::string_view line) noexcept
{
	if (line.size() < 3 || !IsDigit(line[0]) || !IsDigit(line[1]) || !IsDigit(line[2]))
	{
		return std::nullopt;
	}

	StatusLine status;
	status.code = (line[0] - '0') * 100 + (line[1] - '0') * 10 + (line[2] - '0');

	if (line.size() > 3)
	{
		if (line[3] != ' ')
		{
			return std::nullopt;
		}
		status.text = line.substr(4);
	}

	return status;
}

bool MatchesEchoedMessageId(std::string_view statusText, std::string_view expectedId) noexcept
{
	const std::string_view echoed = ExtractEchoedMessageId(statusText);
	if (echoed.empty())
	{
		// RFC 3977 6.2.3 requires the echo on 222; accepted here as a tolerance for servers that omit it.
		return true;
	}

	// RFC 3977 3.6: message-ids are equal only if they consist of the same octets, so no case folding.
	return echoed == StripAngleBrackets(expectedId);
}

} // namespace network::nntp
