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

#ifndef NETWORK_SOCKET_TRANSPORT_H
#define NETWORK_SOCKET_TRANSPORT_H

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <tuple>
#include <type_traits>
#include <utility>

#include <boost/asio/post.hpp>
#include <boost/asio/this_coro.hpp>
#include <openssl/ssl.h>

#include "Transport.h"

namespace network
{

namespace detail
{

struct NoSslContext
{
};

}

/**
 * Thread-confined shared engine for raw and TLS transports.
 * Connect/Handshake, Read, Send, SetReadCap, Close and LocalEndpoint run on the executor.
 * Timer and read-watch callbacks hold weak references; active operations hold strong self.
 */
template <typename Stream>
class SocketTransport
	: public Transport
	, public std::enable_shared_from_this<SocketTransport<Stream>>
{
public:
	enum class State : uint8_t
	{
		Disconnected,
		Connecting,
		Handshaking,
		Connected,
		Closing
	};

	State GetState() const noexcept { return m_state.load(std::memory_order_acquire); }
	bool IsConnected() const noexcept { return GetState() == State::Connected; }

	Awaitable<Result<void>> Close() override { return CloseImpl(); }
	Awaitable<Result<void>> Send(ConstBuffer buffer) override { return SendImpl(buffer); }
	Awaitable<Result<size_t>> Read(MutableBuffer buffer) override { return ReadImpl(buffer); }
	bool HasBufferedInput() noexcept override
	{
		auto& socket = m_stream.lowest_layer();
		if (!socket.is_open())
		{
			return false;
		}
		if constexpr (IS_TLS)
		{
			if (SSL_pending(m_stream.native_handle()) > 0)
			{
				return true;
			}
		}
		// shortcut: TLS bytes asio holds but OpenSSL has not decrypted are not visible; this is only a load hint
		ErrorCode ec;
		return socket.available(ec) > 0 && !ec;
	}
	void SetReadCap(std::optional<std::chrono::steady_clock::time_point> cap) override { SetReadCapImpl(cap); }
	void Cancel() noexcept override { CancelImpl(); }
	tcp::endpoint LocalEndpoint() noexcept override { return LocalEndpointImpl(); }

protected:
	static constexpr bool IS_TLS = std::is_same_v<Stream, ssl::stream<tcp::socket>>;

	SocketTransport(Executor executor, Options options)
		: m_executor{executor}
		, m_options{std::move(options)}
		, m_sslCtx{}
		, m_stream{m_executor}
		, m_connectTimer{m_executor}
		, m_readWatch{m_executor}
		, m_writeTimer{m_executor}
	{
	}

	SocketTransport(Executor executor, Options options, tcp::socket socket)
		requires std::is_same_v<Stream, tcp::socket>
		: m_executor{executor}
		, m_options{std::move(options)}
		, m_sslCtx{}
		, m_stream{std::move(socket)}
		, m_connectTimer{m_executor}
		, m_readWatch{m_executor}
		, m_writeTimer{m_executor}
	{
	}

	SocketTransport(Executor executor, Options options, std::shared_ptr<ssl::context> sslCtx, tcp::socket socket)
		requires std::is_same_v<Stream, ssl::stream<tcp::socket>>
		: m_executor{executor}
		, m_options{std::move(options)}
		, m_sslCtx{std::move(sslCtx)}
		, m_stream{MakeTlsStream(m_sslCtx, std::move(socket))}
		, m_connectTimer{m_executor}
		, m_readWatch{m_executor}
		, m_writeTimer{m_executor}
	{
	}

	/// The stream is constructed from the context it borrows; the context member is declared before the stream.
	static Stream MakeTlsStream(const std::shared_ptr<ssl::context>& sslCtx, tcp::socket socket)
		requires std::is_same_v<Stream, ssl::stream<tcp::socket>>
	{
		if (!sslCtx)
		{
			throw std::invalid_argument("TLS context is required");
		}
		return Stream(std::move(socket), *sslCtx);
	}

	SocketTransport(const SocketTransport&) = delete;
	SocketTransport& operator=(const SocketTransport&) = delete;
	SocketTransport(SocketTransport&&) = delete;
	SocketTransport& operator=(SocketTransport&&) = delete;

	~SocketTransport() override
	{
		ForceCloseSocket();
	}

	/// A deadline guard: the timer plus the state that rejects a stale expiry.
	struct TimerSlot
	{
		explicit TimerSlot(Executor executor) : timer{executor} {}

		SteadyTimer timer;
		uint64_t generation{0};
		bool timedOut{false};
	};

	/**
	 * The read deadline: one wait per connection. A deadline that moves later leaves the pending wait alone, which then
	 * fires early and re-arms; only an earlier one replaces it. The wait holds a weak reference to the connection.
	 */
	struct ReadWatch
	{
		explicit ReadWatch(Executor executor) : timer{executor} {}

		SteadyTimer timer;
		/// The read's own deadline, anchored at read start; cap changes never move it.
		std::chrono::steady_clock::time_point baseDeadline{std::chrono::steady_clock::time_point::max()};
		/// The effective deadline: the earlier of baseDeadline and the read cap.
		std::chrono::steady_clock::time_point deadline{};
		/// The deadline the pending wait was armed for; a read that moves the deadline earlier re-arms the wait.
		std::chrono::steady_clock::time_point scheduled{};
		/// Stale waits (completed before a re-arm) see a generation mismatch and do nothing.
		uint64_t generation{0};
		bool active{false};
		bool waiting{false};
		bool timedOut{false};
	};

	tcp::socket& GetRawSocket() noexcept
	{
		if constexpr (IS_TLS)
		{
			return m_stream.next_layer();
		}
		else
		{
			return m_stream;
		}
	}

	void ArmTimer(TimerSlot& slot, std::chrono::milliseconds timeout)
	{
		slot.timedOut = false;
		if (timeout <= std::chrono::milliseconds::zero())
		{
			return;
		}

		const auto armed = ++slot.generation;
		slot.timer.expires_after(timeout);
		slot.timer.async_wait([weak = this->weak_from_this(), &slot, armed](ErrorCode ec)
		{
			if (ec) return;
			auto self = weak.lock();
			if (!self) return;
			if (armed != slot.generation) return;
			slot.timedOut = true;
			self->CloseNow();
		});
	}

	void DisarmTimer(TimerSlot& slot) noexcept
	{
		++slot.generation;
		slot.timer.cancel();
	}

	void ArmReadWatch(std::chrono::milliseconds timeout)
	{
		m_readWatch.timedOut = false;
		const bool limited = timeout > std::chrono::milliseconds::zero();
		m_readWatch.baseDeadline = limited
			? std::chrono::steady_clock::now() + timeout
			: std::chrono::steady_clock::time_point::max();
		UpdateReadWatch();
	}

	void UpdateReadWatch()
	{
		const bool limited = m_readWatch.baseDeadline != std::chrono::steady_clock::time_point::max();
		m_readWatch.active = limited || m_readCap.has_value();
		m_readWatch.deadline = m_readCap && *m_readCap < m_readWatch.baseDeadline
			? *m_readCap
			: m_readWatch.baseDeadline;
		if (m_readWatch.active && (!m_readWatch.waiting || m_readWatch.deadline < m_readWatch.scheduled))
		{
			ScheduleReadWatch();
		}
	}

	void SetReadCapImpl(std::optional<std::chrono::steady_clock::time_point> cap)
	{
		m_readCap = cap;
		if (m_readWatch.active || m_readPending)
		{
			UpdateReadWatch();
		}
	}

	// Not a cancel: a cancel would complete the wait and cost a completion per read. The pending wait returns at its deadline and does nothing while inactive.
	void DisarmReadWatch() noexcept
	{
		m_readWatch.active = false;
	}

	void ScheduleReadWatch()
	{
		m_readWatch.waiting = true;
		m_readWatch.scheduled = m_readWatch.deadline;
		const uint64_t armed = ++m_readWatch.generation;
		// expires_at cancels a pending wait; its handler then sees ec and returns without touching the state.
		m_readWatch.timer.expires_at(m_readWatch.deadline);
		m_readWatch.timer.async_wait([weak = this->weak_from_this(), armed](ErrorCode ec)
		{
			if (ec) return;
			if (auto self = weak.lock()) self->OnReadWatch(armed);
		});
	}

	void OnReadWatch(uint64_t armed)
	{
		if (armed != m_readWatch.generation) return;
		m_readWatch.waiting = false;
		if (!m_readWatch.active) return;
		if (std::chrono::steady_clock::now() < m_readWatch.deadline)
		{
			ScheduleReadWatch();
			return;
		}
		m_readWatch.active = false;
		m_readWatch.timedOut = true;
		CloseNow();
	}

	void ForceCloseSocket() noexcept
	{
		m_state.store(State::Disconnected, std::memory_order_release);

		auto& socket = GetRawSocket();
		if (socket.is_open())
		{
			ErrorCode ec;
			std::ignore = socket.shutdown(tcp::socket::shutdown_both, ec);
			std::ignore = socket.close(ec);
		}
	}

	void CloseNow() noexcept
	{
		DisarmTimer(m_connectTimer);
		DisarmReadWatch();
		DisarmTimer(m_writeTimer);
		ForceCloseSocket();
	}

	/// Maps a failed transport operation: a user cancel wins, then the timer that fired, then the OS error.
	Error FailureOf(ErrorCode ec, bool timedOut) const noexcept
	{
		if (m_canceled.load(std::memory_order_acquire)) return Error::Canceled;
		if (timedOut) return Error::Timeout;
		return FromAsio(ec);
	}

	void CancelImpl() noexcept
	{
		if (m_canceled.exchange(true, std::memory_order_acq_rel))
		{
			return;
		}

		if (auto self = this->weak_from_this().lock())
		{
			try
			{
				asio::post(m_executor, [self = std::move(self)] { self->CloseNow(); });
			}
			catch (...)
			{
			}
		}
	}

	tcp::endpoint LocalEndpointImpl() noexcept
	{
		ErrorCode ec;
		auto endpoint = GetRawSocket().local_endpoint(ec);
		return ec ? tcp::endpoint{} : endpoint;
	}

	Awaitable<Result<void>> CloseImpl()
	{
		auto self = this->weak_from_this().lock();
		// A cancelled caller must still finish the close, so the cancellation throw is suppressed here and restored after.
		const bool throwIfCancelled = co_await asio::this_coro::throw_if_cancelled();
		co_await asio::this_coro::throw_if_cancelled(false);
		auto result = co_await CloseConnection();
		co_await asio::this_coro::throw_if_cancelled(throwIfCancelled);
		co_return result;
	}

	Awaitable<Result<void>> CloseConnection()
	{
		if (m_released)
		{
			co_return Error::InvalidState;
		}

		if (m_state.load(std::memory_order_acquire) == State::Disconnected)
		{
			CloseNow();
			co_return Result<void>{};
		}

		const bool connected = m_state.load(std::memory_order_acquire) == State::Connected;
		m_state.store(State::Closing, std::memory_order_release);

		ErrorCode ec;
		if constexpr (IS_TLS)
		{
			if (connected && m_stream.lowest_layer().is_open())
			{
				static constexpr auto TIMEOUT = std::chrono::seconds{2};
				ArmTimer(m_writeTimer, TIMEOUT);

				std::tie(ec) = co_await m_stream.async_shutdown(
					asio::as_tuple(asio::use_awaitable));
				DisarmTimer(m_writeTimer);
			}
		}

		DisarmTimer(m_connectTimer);
		DisarmReadWatch();
		DisarmTimer(m_writeTimer);
		ForceCloseSocket();

		// The peer closing first is a normal close, not a failure.
		if (!ec || ec == asio::error::eof || ec == ssl::error::stream_truncated)
		{
			co_return Result<void>{};
		}
		co_return FailureOf(ec, m_writeTimer.timedOut);
	}

	Awaitable<Result<void>> WriteAll(ConstBuffer buffer)
	{
		ErrorCode ec;
		ArmTimer(m_writeTimer, m_options.writeTimeout);

		std::tie(ec, std::ignore) = co_await asio::async_write(
			m_stream, buffer, asio::as_tuple(asio::use_awaitable));
		DisarmTimer(m_writeTimer);

		if (ec) co_return FailureOf(ec, m_writeTimer.timedOut);

		co_return Result<void>{};
	}

	Awaitable<Result<size_t>> ReadSome(MutableBuffer buffer)
	{
		if (m_readCap && std::chrono::steady_clock::now() >= *m_readCap)
		{
			CloseNow();
			co_return FailureOf(ErrorCode{}, true);
		}
		ErrorCode ec;
		size_t n = 0;
		ArmReadWatch(m_options.readTimeout);

		std::tie(ec, n) = co_await m_stream.async_read_some(buffer, asio::as_tuple(asio::use_awaitable));
		DisarmReadWatch();

		if (ec) co_return FailureOf(ec, m_readWatch.timedOut);
		co_return n;
	}

	Awaitable<Result<void>> SendImpl(ConstBuffer buffer)
	{
		auto self = this->shared_from_this();
		if (m_state.load(std::memory_order_acquire) != State::Connected)
		{
			co_return Error::InvalidState;
		}

		if (m_writePending)
		{
			co_return Error::InvalidState;
		}
		m_writePending = true;
		m_ioStarted = true;

		Result<void> result = co_await WriteAll(buffer);

		m_writePending = false;
		if (!result)
		{
			ForceCloseSocket();
		}

		co_return result;
	}

	Awaitable<Result<size_t>> ReadImpl(MutableBuffer buffer)
	{
		auto self = this->shared_from_this();
		if (m_state.load(std::memory_order_acquire) != State::Connected)
		{
			co_return Error::InvalidState;
		}

		if (m_readPending)
		{
			co_return Error::InvalidState;
		}
		m_readPending = true;
		m_ioStarted = true;

		Result<size_t> result = co_await ReadSome(buffer);

		m_readPending = false;
		if (!result)
		{
			ForceCloseSocket();
			co_return result;
		}

		co_return result.value();
	}

	using SslContextMember = std::conditional_t<
		std::is_same_v<Stream, ssl::stream<tcp::socket>>,
		std::shared_ptr<ssl::context>,
		detail::NoSslContext>;

	Executor m_executor;
	Options m_options;
	[[no_unique_address]] SslContextMember m_sslCtx;
	Stream m_stream;
	std::atomic<State> m_state{State::Disconnected};
	std::atomic<bool> m_canceled{false};
	TimerSlot m_connectTimer;
	ReadWatch m_readWatch;
	TimerSlot m_writeTimer;
	bool m_readPending{false};
	bool m_writePending{false};
	bool m_ioStarted{false};
	bool m_released{false};
	std::optional<std::chrono::steady_clock::time_point> m_readCap;
};

} // namespace network

#endif // NETWORK_SOCKET_TRANSPORT_H
