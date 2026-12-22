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
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */

#ifndef NNTP_UU_FIXTURES_H
#define NNTP_UU_FIXTURES_H

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>

namespace uu_fixtures
{

// Canonical uuencode: a length byte and 6-bit digits offset by 32, zero written as '`'.
inline std::string EncodeUuLine(const std::string& data)
{
	if (data.size() > 45)
	{
		throw std::invalid_argument("uuencode line holds at most 45 bytes");
	}

	std::string line(1, static_cast<char>(data.size() + 32));
	for (size_t i = 0; i < data.size(); i += 3)
	{
		uint32_t value = static_cast<unsigned char>(data[i]) << 16;
		if (i + 1 < data.size())
		{
			value |= static_cast<unsigned char>(data[i + 1]) << 8;
		}
		if (i + 2 < data.size())
		{
			value |= static_cast<unsigned char>(data[i + 2]);
		}
		for (int shift = 18; shift >= 0; shift -= 6)
		{
			const uint32_t digit = (value >> shift) & 0x3f;
			line += digit == 0 ? '`' : static_cast<char>(digit + 32);
		}
	}
	return line;
}

/// A complete uuencoded article body (begin line, lines, end line, dot terminator).
inline std::string EncodeUuArticle(const std::string& name, const std::string& data)
{
	std::string article = "begin 644 " + name + "\r\n";
	for (size_t offset = 0; offset < data.size(); offset += 45)
	{
		article += EncodeUuLine(data.substr(offset, 45)) + "\r\n";
	}
	return article + "`\r\nend\r\n.\r\n";
}

} // namespace uu_fixtures

#endif // NNTP_UU_FIXTURES_H
