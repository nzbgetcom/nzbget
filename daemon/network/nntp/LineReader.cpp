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

namespace network::nntp
{

/// Takes one LF-terminated line (CR stripped) from `buffer`; an over-long line is dropped and reported as TooLong.
Line TakeLine(ReadBuffer& buffer, size_t maxLength)
{
	const std::span<char> pending = buffer.Pending();
	const std::string_view data{pending.data(), pending.size()};
	// A valid line ends within maxLength + 2 bytes, so the common path searches only that window.
	const std::string_view searchWindow = data.substr(0, std::min(data.size(), maxLength + 2));
	const size_t newline = searchWindow.find('\n');
	if (newline == std::string_view::npos)
	{
		if (data.size() > maxLength + 1)
		{
			// Consume through the over-long line's LF so the complete lines buffered after it survive.
			const size_t overlongEnd = data.find('\n');
			buffer.Consume(overlongEnd == std::string_view::npos ? data.size() : overlongEnd + 1);
			return {LineStatus::TooLong, {}};
		}

		return {LineStatus::NeedMore, {}};
	}

	size_t length = newline;
	if (length > 0 && data[length - 1] == '\r')
	{
		--length;
	}

	const std::string_view line = data.substr(0, length);
	buffer.Consume(newline + 1);

	if (line.size() > maxLength)
	{
		return {LineStatus::TooLong, {}};
	}

	return {LineStatus::Complete, line};
}

Awaitable<Result<void>> ReadMore(Transport& transport, ReadBuffer& buffer)
{
	const std::span<char> space = buffer.Prepare();
	if (space.empty())
	{
		co_return Error::ProtocolViolation;
	}
	auto read = co_await transport.Read(asio::buffer(space.data(), space.size()));
	if (read.has_error())
	{
		co_return read.error();
	}
	if (read.value() == 0)
	{
		co_return Error::ConnectionLost;
	}
	// A count beyond the offered space would run past the buffer's storage.
	if (read.value() > space.size())
	{
		co_return Error::ProtocolViolation;
	}

	buffer.Commit(read.value());
	co_return Result<void>{};
}

Awaitable<Result<LineRead>> ReadLine(Transport& transport, ReadBuffer& buffer, size_t maxLength)
{
	bool waited = false;
	for (;;)
	{
		const Line line = TakeLine(buffer, maxLength);
		if (line.status == LineStatus::Complete)
		{
			co_return LineRead{line.text, waited};
		}
		if (line.status == LineStatus::TooLong)
		{
			co_return Error::ProtocolViolation;
		}

		waited = waited || !transport.HasBufferedInput();
		if (auto read = co_await ReadMore(transport, buffer); read.has_error())
		{
			co_return read.error();
		}
	}
}

} // namespace network::nntp
