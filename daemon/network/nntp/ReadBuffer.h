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

/// Fixed-capacity buffer of unconsumed bytes in [begin, end); it never grows, so peer data cannot exceed CAPACITY.
/// Spans from Pending() and Prepare() are invalidated by the next Prepare().
class ReadBuffer final
{
public:
	static constexpr size_t CAPACITY = size_t{256} * 1024;
	static constexpr size_t COMPACT_THRESHOLD = size_t{64} * 1024;

	std::span<char> Pending() noexcept { return {m_data.data() + m_begin, m_end - m_begin}; }

	/// Consuming more than Pending() holds is clamped: an over-report must not move begin past end.
	void Consume(size_t count) noexcept { m_begin += std::min(count, m_end - m_begin); }

	/// Free space to read into. Pending bytes move to the front first only when the free tail is below COMPACT_THRESHOLD; empty when full.
	std::span<char> Prepare() noexcept
	{
		if (m_begin == m_end)
		{
			m_begin = 0;
			m_end = 0;
			return {m_data.data(), CAPACITY};
		}

		if (m_begin > 0 && (CAPACITY - m_end) < COMPACT_THRESHOLD)
		{
			const size_t pending = m_end - m_begin;
			std::memmove(m_data.data(), m_data.data() + m_begin, pending);
			m_begin = 0;
			m_end = pending;
		}

		return {m_data.data() + m_end, CAPACITY - m_end};
	}

	void Commit(size_t count) noexcept { m_end += std::min(count, CAPACITY - m_end); }

private:
	std::array<char, CAPACITY> m_data{};
	size_t m_begin{0};
	size_t m_end{0};
};

} // namespace network::nntp

#endif // NETWORK_READ_BUFFER_H
