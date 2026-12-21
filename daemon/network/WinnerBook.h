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
	/// Default flight length; the selector stretches it past a longer connectTimeout.
	static constexpr auto FLIGHT_EXPIRY = std::chrono::seconds{30};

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

	/// Starts a flight for the caller when no winner is known and no flight is live; returns its token, or nullopt.
	std::optional<uint64_t> BeginProbe(const std::string& host, uint16_t port, IPVersion version, Clock::time_point now,
		Clock::duration expiry)
	{
		Entry& entry = m_entries[Key{host, port, version}];
		const bool known = entry.known && now < entry.knownUntil;
		const bool flying = entry.flight && now < entry.flight->until;
		if (known || flying)
		{
			return std::nullopt;
		}
		const uint64_t token = ++m_probeToken;
		entry.flight = Flight{token, now + expiry};
		Evict(now);
		return token;
	}

	/// The live flight's deadline, or std::nullopt when no flight is live.
	std::optional<Clock::time_point> FlightUntil(const std::string& host, uint16_t port, IPVersion version,
		Clock::time_point now) const
	{
		const auto it = m_entries.find(Key{host, port, version});
		if (it == m_entries.end() || !it->second.flight || now >= it->second.flight->until)
		{
			return std::nullopt;
		}
		return it->second.flight->until;
	}

	/// The probe found a winner: records it, ends the flight, and returns the winner's generation.
	/// Recorded only after the winner's TLS handshake succeeded, so a bad address is never remembered.
	/// Returns 0 without recording when @p flightToken is given and does not match the stored flight.
	uint64_t RecordWinner(const std::string& host, uint16_t port, IPVersion version, tcp::endpoint winner,
		Clock::time_point now, std::optional<uint64_t> flightToken = std::nullopt)
	{
		const Key key{host, port, version};
		auto it = m_entries.find(key);
		if (flightToken && (it == m_entries.end() || !it->second.flight || it->second.flight->token != *flightToken))
		{
			return 0;
		}
		if (it == m_entries.end())
		{
			it = m_entries.emplace(key, Entry{}).first;
		}
		Entry& entry = it->second;
		entry.flight.reset();
		entry.known = Known{std::move(winner), ++m_generation};
		entry.knownUntil = now + TTL;
		const uint64_t generation = entry.known->generation;
		Evict(now);
		return generation;
	}

	/// Ends the matching flight, so the next dial may probe again; a stale token leaves a newer flight alone.
	/// Returns whether the flight was cleared.
	bool EndProbe(const std::string& host, uint16_t port, IPVersion version, uint64_t token)
	{
		const auto it = m_entries.find(Key{host, port, version});
		if (it == m_entries.end() || !it->second.flight || it->second.flight->token != token)
		{
			return false;
		}
		it->second.flight.reset();
		return true;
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
	struct Flight
	{
		uint64_t token;
		Clock::time_point until;
	};

	struct Entry
	{
		std::optional<Known> known;
		Clock::time_point knownUntil{};
		std::optional<Flight> flight;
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
				const bool flying = it->second.flight && now < it->second.flight->until;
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
	uint64_t m_probeToken{0};
};

}

#endif // NETWORK_WINNER_BOOK_H
