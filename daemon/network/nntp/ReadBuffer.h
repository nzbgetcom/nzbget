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

#ifndef NETWORK_READ_BUFFER_H
#define NETWORK_READ_BUFFER_H

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <span>

namespace network::nntp
{

/// Fixed-capacity buffer; it never grows, so peer data cannot exceed CAPACITY.
/// Layout: [0, m_stagedEnd) holds decoded bytes not yet written out, [m_begin, m_end) holds unconsumed input,
/// and m_stagedEnd <= m_begin. Spans from Pending(), DecodeDest() and Prepare() are invalidated by the next Prepare().
class ReadBuffer final
{
public:
	static constexpr size_t CACHE_LINE_SIZE = 64;
	static constexpr size_t CAPACITY = size_t{CACHE_LINE_SIZE} * 1024;
	/// Free tail that holds one TLS record (the largest read); below it, compaction and staged writes happen.
	static constexpr size_t RECORD_ROOM = size_t{16} * 1024;
	// Half full of pending input, the free tail still holds one record: a smaller buffer would short-read.
	static_assert(CAPACITY >= 2 * RECORD_ROOM);

	std::span<char> Pending() noexcept { return {m_data.data() + m_begin, m_end - m_begin}; }
	bool InputEmpty() const noexcept { return m_begin == m_end; }

	/// Consuming more than Pending() holds is clamped: an over-report must not move begin past end.
	void Consume(size_t count) noexcept { m_begin += std::min(count, m_end - m_begin); }

	/// Free space to read into. Pending bytes move to the front first only when nothing is staged and the free tail
	/// is below RECORD_ROOM; empty when full.
	std::span<char> Prepare() noexcept
	{
		if (m_begin == m_end && m_stagedEnd == 0)
		{
			m_begin = 0;
			m_end = 0;
			return {m_data.data(), CAPACITY};
		}

		if (m_stagedEnd == 0 && m_begin > 0 && (CAPACITY - m_end) < RECORD_ROOM)
		{
			const size_t pending = m_end - m_begin;
			std::memmove(m_data.data(), m_data.data() + m_begin, pending);
			m_begin = 0;
			m_end = pending;
		}

		return {m_data.data() + m_end, CAPACITY - m_end};
	}

	void Commit(size_t count) noexcept
	{
		const size_t added = std::min(count, CAPACITY - m_end);
		m_end += added;
		m_totalReceived += added;
	}

	/// Bytes committed over the buffer's lifetime.
	size_t TotalReceived() const noexcept { return m_totalReceived; }

	/// Output space for a decoder: it starts after the staged bytes and runs to end, so it overlaps Pending().
	/// A decoder may write only behind the input it consumes.
	std::span<char> DecodeDest() noexcept { return {m_data.data() + m_stagedEnd, m_end - m_stagedEnd}; }

	/// Marks the next `count` bytes of DecodeDest() as decoded and returns them. Call Consume() first: staged bytes
	/// are clamped to lie behind begin.
	std::span<char> Stage(size_t count) noexcept
	{
		const size_t first = m_stagedEnd;
		m_stagedEnd += std::min(count, m_begin - m_stagedEnd);
		return {m_data.data() + first, m_stagedEnd - first};
	}

	/// Frees the staged bytes; the caller must have written them out first.
	void ReleaseStaged() noexcept { m_stagedEnd = 0; }
	/// Decoded bytes waiting to be written out; they keep their space until ReleaseStaged().
	std::span<char> Staged() noexcept { return {m_data.data(), m_stagedEnd}; }
	/// Space after the last committed byte; Prepare() offers this to a read.
	size_t FreeTail() const noexcept { return CAPACITY - m_end; }

private:
	alignas(CACHE_LINE_SIZE) std::array<char, CAPACITY> m_data{};
	size_t m_begin{0};
	size_t m_end{0};
	size_t m_stagedEnd{0};
	size_t m_totalReceived{0};
};

} // namespace network::nntp

#endif // NETWORK_READ_BUFFER_H
