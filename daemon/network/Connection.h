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

#ifndef NETWORK_CONNECTION_H
#define NETWORK_CONNECTION_H

#include <atomic>
#include <chrono>
#include <optional>

#include "Network.h"
#include "Transport.h"

namespace network
{

/**
 * Thread-confined: Connect, Close, Send and Read must run on the connection's executor.
 * Only Cancel() may be called from any thread.
 */
class Connection final : public Transport, public std::enable_shared_from_this<Connection>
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

	Connection(Executor executor, Options options, std::shared_ptr<ssl::context> sslCtx);
	Connection(const Connection&) = delete;
	Connection& operator=(const Connection&) = delete;
	Connection(Connection&&) = delete;
	Connection& operator=(Connection&&) = delete;
	~Connection();

	/** ConnectTcp then Handshake. */
	Awaitable<Result<void>>   Connect(tcp::endpoint endpoint);
	/** TCP connect to the endpoint; the connection stays Connecting until Handshake. Lets a race connect without TLS. */
	Awaitable<Result<void>>   ConnectTcp(tcp::endpoint endpoint);
	/** TLS handshake on a ConnectTcp connection; a plain connection just becomes Connected. */
	Awaitable<Result<void>>   Handshake();
	/** The endpoint ConnectTcp dialed; default-constructed before. */
	tcp::endpoint Endpoint() const noexcept { return m_endpoint; }
	Awaitable<Result<void>>   Close();
	Awaitable<Result<void>>   Send(ConstBuffer buffer) override;
	Awaitable<Result<void>>   Send(std::span<const ConstBuffer> buffer);
	Awaitable<Result<size_t>> Read(MutableBuffer buffer) override;
	/** Bounds later reads by an absolute time (see Transport). Call on the connection's executor. */
	void SetReadCap(std::optional<std::chrono::steady_clock::time_point> cap) override;

	/** Thread-safe: sets the cancel flag. With a shared owner the socket closes on the connection's executor; without one, pending operations end by their own timers and the socket is released on destruction. */
	void Cancel() noexcept override;

	/** Local address of the socket; default-constructed when not connected. */
	tcp::endpoint LocalEndpoint() noexcept;

	State GetState() const noexcept { return m_state.load(std::memory_order_acquire); }
	bool IsConnected() const noexcept { return GetState() == State::Connected; }

private:
	Socket MakeSocket(Executor executor, std::shared_ptr<ssl::context> sslCtx);
	Awaitable<Result<void>> CloseConnection();
	/** A deadline guard: the timer plus the state that rejects a stale expiry. */
	struct TimerSlot
	{
		explicit TimerSlot(Executor executor) : timer{executor} {}

		SteadyTimer timer;
		uint64_t generation{0};
		bool timedOut{false};
	};

	/**
	 * The read deadline: one wait per connection. A read moves `deadline` and never cancels the wait;
	 * a wait that fires before the deadline re-arms itself. It holds a weak reference, so it does not keep the connection alive.
	 */
	struct ReadWatch
	{
		explicit ReadWatch(Executor executor) : timer{executor} {}

		SteadyTimer timer;
		std::chrono::steady_clock::time_point deadline{};
		/// The deadline the pending wait was armed for; a read that moves the deadline earlier re-arms the wait.
		std::chrono::steady_clock::time_point scheduled{};
		/// Stale waits (completed before a re-arm) see a generation mismatch and do nothing.
		uint64_t generation{0};
		bool active{false};
		bool waiting{false};
		bool timedOut{false};
	};

	void ArmTimer(TimerSlot& slot, std::chrono::milliseconds timeout);
	void DisarmTimer(TimerSlot& slot) noexcept;
	void ArmReadWatch(std::chrono::milliseconds timeout);
	/// Maps a failed transport operation: a user cancel wins, then the timer that fired, then the OS error.
	Error FailureOf(ErrorCode ec, bool timedOut) const noexcept;
	void DisarmReadWatch() noexcept;
	void ScheduleReadWatch();
	void OnReadWatch(uint64_t armed);
	tcp::socket& GetRawSocket() noexcept;
	void ForceCloseSocket() noexcept;
	void ResetSocket() noexcept;
	void CloseNow() noexcept;

	template <typename Stream>
	Awaitable<Result<void>> WriteAll(Stream& stream, std::span<const ConstBuffer> buffers);
	template <typename Stream>
	Awaitable<Result<size_t>> ReadSome(Stream& stream, MutableBuffer buffer);
	/// Takes the TLS bytes already buffered without waiting; a non-would-block error is kept for the next Read.
	size_t DrainTls(ssl::stream<tcp::socket>& stream, MutableBuffer buffer);

	template <typename Op>
	decltype(auto) Dispatch(Op&& op);

	Executor m_executor;
	Options m_options;
	std::shared_ptr<ssl::context> m_sslCtx;
	Socket m_socket;
	std::atomic<State> m_state{State::Disconnected};
	std::atomic<bool> m_canceled{false};
	tcp::endpoint m_endpoint;
	TimerSlot m_connectTimer;
	ReadWatch m_readWatch;
	TimerSlot m_writeTimer;
	bool m_readPending{false};
	bool m_writePending{false};
	/// A read error that followed bytes already returned; the next Read reports it.
	std::optional<Error> m_deferredReadError;
	std::optional<std::chrono::steady_clock::time_point> m_readCap;
};

}

#endif // NETWORK_CONNECTION_H
