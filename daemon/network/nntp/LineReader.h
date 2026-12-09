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

#ifndef NETWORK_LINEREADER_H
#define NETWORK_LINEREADER_H

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "Transport.h"
#include "ReadBuffer.h"

namespace network::nntp
{

enum class LineStatus : uint8_t
{
	Complete,
	NeedMore,
	TooLong
};

struct Line
{
	LineStatus status;
	std::string_view text;
};

/// Extracts one line from buffered data. Accepts LF and CRLF; a CR immediately
/// before LF is stripped. On Complete the line and its terminator are consumed.
/// On TooLong the buffer is consumed through the line's LF if it is buffered, otherwise entirely;
/// in the latter case the rest of the line is still to come, so the caller must treat TooLong as fatal.
/// The returned view is valid until the next ReadBuffer::Prepare().
Line TakeLine(ReadBuffer& buffer, size_t maxLength);

/// Reads one line from the connection, filling `buffer` as needed.
/// ProtocolViolation when the line exceeds maxLength or no more input fits; ConnectionLost on EOF.
/// ProtocolViolation is fatal for the stream: the rest of an over-long line is not skipped, so the caller closes it.
Awaitable<Result<std::string_view>> ReadLine(Transport& transport, ReadBuffer& buffer, size_t maxLength);

/// Appends one read to `buffer`. ProtocolViolation when the buffer is full; ConnectionLost on EOF.
Awaitable<Result<void>> ReadMore(Transport& transport, ReadBuffer& buffer);

} // namespace network::nntp

#endif // NETWORK_LINEREADER_H
