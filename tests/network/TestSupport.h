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

#ifndef NETWORK_TEST_SUPPORT_H
#define NETWORK_TEST_SUPPORT_H

#include "nzbget.h"

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/bind_cancellation_slot.hpp>
#include <boost/asio/cancellation_signal.hpp>
#include <boost/asio/cancellation_type.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/system/system_error.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <filesystem>
#include <future>
#include <mutex>
#include <stdexcept>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>

#include "daemon/network/Network.h"

namespace network
{

namespace test_detail
{

template <typename T>
struct AwaitableValue;

template <typename T, typename Exec>
struct AwaitableValue<asio::awaitable<T, Exec>>
{
	using Type = T;
};

template <typename AwaitableT>
auto RunBlockingImpl(asio::io_context& ctx, AwaitableT&& awaitable, asio::cancellation_slot slot,
	std::chrono::steady_clock::duration timeout)
{
	using Value = typename AwaitableValue<std::decay_t<AwaitableT>>::Type;

	ctx.restart();
	auto work = asio::make_work_guard(ctx);
	std::promise<Value> promise;
	auto future = promise.get_future();
	auto timedOut = std::make_shared<bool>(false);

	SteadyTimer watchdog{ctx};
	watchdog.expires_after(timeout);
	watchdog.async_wait([&ctx, timedOut](ErrorCode ec)
	{
		if (!ec)
		{
			*timedOut = true;
			ctx.stop();
		}
	});

	auto complete = [&ctx, &promise](std::exception_ptr exception, auto&&... values)
	{
		if (exception)
		{
			promise.set_exception(exception);
		}
		else
		{
			promise.set_value(std::forward<decltype(values)>(values)...);
		}
		ctx.stop();
	};
	if (slot.is_connected())
	{
		asio::co_spawn(ctx, std::forward<AwaitableT>(awaitable),
			asio::bind_cancellation_slot(slot, std::move(complete)));
	}
	else
	{
		asio::co_spawn(ctx, std::forward<AwaitableT>(awaitable), std::move(complete));
	}

	ctx.run();
	watchdog.cancel();
	if (*timedOut)
	{
		throw std::runtime_error("RunBlocking timed out");
	}
	return future.get();
}

} // namespace test_detail

/// Generous timeouts for tests that need the transport's timers to fire.
inline Options TestOptions()
{
	Options options;
	options.connectTimeout = std::chrono::seconds{5};
	options.readTimeout = std::chrono::seconds{30};
	options.writeTimeout = std::chrono::seconds{30};
	return options;
}

/// IPv4 loopback endpoint; port 0 binds an ephemeral listener port.
inline tcp::endpoint Loopback(uint16_t port = 0)
{
	return tcp::endpoint(asio::ip::make_address("127.0.0.1"), port);
}

/**
 * Runs one awaitable to completion on @p ctx without a stopper thread.
 * The work guard keeps the context alive even while the awaitable waits on a foreign thread;
 * the watchdog is only a generous hang guard.
 */
template <typename AwaitableT>
auto RunBlocking(asio::io_context& ctx, AwaitableT&& awaitable,
	std::chrono::steady_clock::duration timeout = std::chrono::seconds{60})
{
	return test_detail::RunBlockingImpl(ctx, std::forward<AwaitableT>(awaitable),
		asio::cancellation_slot{}, timeout);
}

template <typename AwaitableT>
auto RunBlocking(asio::io_context& ctx, AwaitableT&& awaitable, asio::cancellation_slot slot,
	std::chrono::steady_clock::duration timeout = std::chrono::seconds{60})
{
	return test_detail::RunBlockingImpl(ctx, std::forward<AwaitableT>(awaitable), slot, timeout);
}

/// Runs previously posted handlers on @p ctx before returning.
inline void Drain(asio::io_context& ctx)
{
	RunBlocking(ctx, []() -> Awaitable<void> { co_return; }());
}

/**
 * Awaitable one-shot event: Wait() suspends on a max-expiry timer and Open() cancels it.
 * Both run on the same executor, so no wall-clock wait is involved.
 */
class AsyncGate
{
public:
	explicit AsyncGate(Executor executor) : m_timer{executor, std::chrono::steady_clock::time_point::max()} {}

	Awaitable<void> Wait()
	{
		if (!m_open)
		{
			auto [ec] = co_await m_timer.async_wait(asio::as_tuple(asio::use_awaitable));
			if (ec && !m_open)
			{
				// A cancellation of the waiter must not look like Open().
				throw boost::system::system_error{ec};
			}
		}
	}

	void Open()
	{
		m_open = true;
		m_timer.cancel();
	}

private:
	SteadyTimer m_timer;
	bool m_open{false};
};

/// Emits a cancellation signal once @p gate opens.
inline Awaitable<void> CancelWhenOpen(std::shared_ptr<AsyncGate> gate, std::shared_ptr<asio::cancellation_signal> signal)
{
	co_await gate->Wait();
	signal->emit(asio::cancellation_type::all);
}

/// Cross-thread latch for tests whose callers run on an ExecutorPool.
class Latch
{
public:
	explicit Latch(int count = 1) : m_remaining{count} {}

	void CountDown()
	{
		bool notify = false;
		{
			std::lock_guard lock{m_mutex};
			if (m_remaining > 0 && --m_remaining == 0)
			{
				notify = true;
			}
		}
		if (notify)
		{
			m_cv.notify_all();
		}
	}

	void Wait()
	{
		std::unique_lock lock{m_mutex};
		m_cv.wait(lock, [this] { return m_remaining == 0; });
	}

	bool WaitFor(std::chrono::steady_clock::duration timeout)
	{
		std::unique_lock lock{m_mutex};
		return m_cv.wait_for(lock, timeout, [this] { return m_remaining == 0; });
	}

private:
	std::mutex m_mutex;
	std::condition_variable m_cv;
	int m_remaining;
};

namespace test_detail
{

inline std::string UniqueName(const std::string& prefix)
{
	static std::atomic<uint64_t> counter{0};
	const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
	return prefix + std::to_string(now) + "-" + std::to_string(counter.fetch_add(1));
}

} // namespace test_detail

/// Removes its temporary directory on destruction, including during stack unwinding.
class TempDir
{
public:
	explicit TempDir(std::string prefix = "nzbget-network-test-")
	{
		std::error_code ec;
		const auto base = std::filesystem::temp_directory_path(ec);
		if (ec)
		{
			throw std::runtime_error("cannot access temporary directory");
		}
		m_path = base / test_detail::UniqueName(std::move(prefix));
		if (!std::filesystem::create_directory(m_path, ec) || ec)
		{
			throw std::runtime_error("cannot create temporary directory");
		}
	}

	~TempDir()
	{
		std::error_code ec;
		std::filesystem::remove_all(m_path, ec);
	}

	TempDir(const TempDir&) = delete;
	TempDir& operator=(const TempDir&) = delete;
	TempDir(TempDir&&) = delete;
	TempDir& operator=(TempDir&&) = delete;

	const std::filesystem::path& Path() const noexcept { return m_path; }

private:
	std::filesystem::path m_path;
};

} // namespace network

#endif // NETWORK_TEST_SUPPORT_H
