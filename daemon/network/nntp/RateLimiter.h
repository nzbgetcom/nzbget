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

#ifndef NETWORK_NNTP_RATE_LIMITER_H
#define NETWORK_NNTP_RATE_LIMITER_H

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>

namespace network::nntp
{

/// Byte-rate limiter on a virtual timeline: each acquire books its bytes after the debt already
/// booked and returns how long the caller must wait. Time is passed in (monotonic nanoseconds)
/// so the rule stays testable. Safe to call from several executors.
class RateLimiter
{
public:
	explicit RateLimiter(size_t bytesPerSec = 0) : m_rateLimit(bytesPerSec) {}


	/// Changes the rate. Debt booked at the old rate is rescaled to the new one; 0 drops all debt.
	void SetRateLimit(size_t bytesPerSec, int64_t nowNs)
	{
		const size_t oldLimit = m_rateLimit.exchange(bytesPerSec, std::memory_order_relaxed);
		if (bytesPerSec == 0)
		{
			m_nextTimeNs.store(nowNs, std::memory_order_relaxed);
		}
		else
		{
			int64_t next = m_nextTimeNs.load(std::memory_order_relaxed);
			int64_t rescaled = nowNs;
			do
			{
				rescaled = nowNs;
				if (next > nowNs && oldLimit > 0)
				{
					const double debtBytes = static_cast<double>(next - nowNs) / SEC_NS * static_cast<double>(oldLimit);
					rescaled = nowNs + static_cast<int64_t>(debtBytes / static_cast<double>(bytesPerSec) * SEC_NS);
				}
			} while (!m_nextTimeNs.compare_exchange_weak(next, rescaled, std::memory_order_relaxed));
		}
	}

	/// Books bytes and returns the wait before they may be sent.
	std::chrono::microseconds AcquireDelay(size_t bytes, int64_t nowNs)
	{
		const size_t limit = m_rateLimit.load(std::memory_order_relaxed);
		if (limit == 0)
		{
			return std::chrono::microseconds{0};
		}

		// shortcut: int64 nanoseconds overflow after ~292 years of booked debt, not guarded; callers pass article-sized
		// bytes, upgrade if bytes can be unbounded
		const int64_t durationNs =
			static_cast<int64_t>(static_cast<double>(bytes) / static_cast<double>(limit) * SEC_NS);
		int64_t next = m_nextTimeNs.load(std::memory_order_relaxed);
		int64_t start = 0;
		do
		{
			start = std::max(nowNs, next);
		} while (!m_nextTimeNs.compare_exchange_weak(next, start + durationNs, std::memory_order_relaxed));

		return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::nanoseconds(start - nowNs));
	}

	/// Monotonic clock in nanoseconds: the time base every call above expects.
	static int64_t NowNs() noexcept
	{
		return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
			.count();
	}

private:
	static constexpr double SEC_NS = 1'000'000'000.0;

	std::atomic<size_t> m_rateLimit;
	std::atomic<int64_t> m_nextTimeNs{0};
};

} // namespace network::nntp

#endif
