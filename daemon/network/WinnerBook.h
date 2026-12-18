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

#ifndef NETWORK_WINNER_BOOK_H
#define NETWORK_WINNER_BOOK_H

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <tuple>
#include <utility>

#include "Network.h"

namespace network
{

/**
 * Remembers which endpoint won the last dial to a host:port, so later dials go straight to it.
 * Pure policy: time is passed in and nothing does I/O. Callers serialise access.
 *
 * At most one probe per key is in flight: BeginProbe refuses while another probe runs or a winner is known, and the
 * caller waits. A flight expires as a backstop, so a probe whose owner vanished cannot block the key for good.
 */
class WinnerBook
{
public:
	using Clock = std::chrono::steady_clock;
	using Key = std::tuple<std::string, uint16_t, IPVersion>;

	static constexpr size_t MAX_KEYS = 64;
	static constexpr auto TTL = std::chrono::seconds{60};
	/// Must exceed the longest live probe; a shorter flight only lets a second probe start alongside the first.
	static constexpr auto FLIGHT_EXPIRY = std::chrono::seconds{30};
	static_assert(FLIGHT_EXPIRY >= DIAL_CEILING, "a flight must outlast the longest dial");

	struct Known
	{
		tcp::endpoint winner;
		uint64_t generation;
	};

	/// The winner recorded for the key, or std::nullopt when none is known or its TTL ended.
	std::optional<Known> Find(const std::string& host, uint16_t port, IPVersion version, Clock::time_point now) const
	{
		const auto it = m_entries.find(Key{host, port, version});
		if (it == m_entries.end() || !it->second.known || now >= it->second.knownUntil)
		{
			return std::nullopt;
		}
		return it->second.known;
	}

	/// True when the caller must probe. False when a winner is known or another probe is in flight.
	bool BeginProbe(const std::string& host, uint16_t port, IPVersion version, Clock::time_point now)
	{
		Entry& entry = m_entries[Key{host, port, version}];
		const bool known = entry.known && now < entry.knownUntil;
		const bool flying = entry.flightUntil && now < *entry.flightUntil;
		if (known || flying)
		{
			return false;
		}
		entry.flightUntil = now + FLIGHT_EXPIRY;
		Evict(now);
		return true;
	}

	/// The probe found a winner: records it, ends the flight, and returns the winner's generation.
	/// Recorded only after the winner's TLS handshake succeeded, so a bad address is never remembered.
	uint64_t RecordWinner(const std::string& host, uint16_t port, IPVersion version, tcp::endpoint winner, Clock::time_point now)
	{
		Entry& entry = m_entries[Key{host, port, version}];
		entry.flightUntil.reset();
		entry.known = Known{std::move(winner), ++m_generation};
		entry.knownUntil = now + TTL;
		const uint64_t generation = entry.known->generation;
		Evict(now);
		return generation;
	}

	/// The probe ended without a winner, so the next dial may probe again. A probe that outlived FLIGHT_EXPIRY can end
	/// a newer flight; the cost is one extra probe, not a wrong winner.
	void EndProbe(const std::string& host, uint16_t port, IPVersion version)
	{
		const auto it = m_entries.find(Key{host, port, version});
		if (it != m_entries.end())
		{
			it->second.flightUntil.reset();
		}
	}

	/// A failed dial to the winner of @p generation forgets it. A newer winner, recorded since, is kept.
	void Invalidate(const std::string& host, uint16_t port, IPVersion version, uint64_t generation)
	{
		const auto it = m_entries.find(Key{host, port, version});
		if (it != m_entries.end() && it->second.known && it->second.known->generation == generation)
		{
			it->second.known.reset();
		}
	}

private:
	struct Entry
	{
		std::optional<Known> known;
		Clock::time_point knownUntil{};
		std::optional<Clock::time_point> flightUntil;
	};

	/// Above MAX_KEYS, drops the entry whose winner expires first; keys without a winner expire first of all.
	/// Keys with a live flight are never dropped, so the table can exceed MAX_KEYS while probes are in flight.
	void Evict(Clock::time_point now)
	{
		while (m_entries.size() > MAX_KEYS)
		{
			auto victim = m_entries.end();
			for (auto it = m_entries.begin(); it != m_entries.end(); ++it)
			{
				const bool flying = it->second.flightUntil && now < *it->second.flightUntil;
				if (flying)
				{
					continue;
				}
				if (victim == m_entries.end() || ExpiresBefore(it->second, victim->second))
				{
					victim = it;
				}
			}
			if (victim == m_entries.end())
			{
				return;
			}
			m_entries.erase(victim);
		}
	}

	static bool ExpiresBefore(const Entry& lhs, const Entry& rhs)
	{
		const auto expiry = [](const Entry& entry) { return entry.known ? entry.knownUntil : Clock::time_point::min(); };
		return expiry(lhs) < expiry(rhs);
	}

	std::map<Key, Entry> m_entries;
	uint64_t m_generation{0};
};

}

#endif // NETWORK_WINNER_BOOK_H
