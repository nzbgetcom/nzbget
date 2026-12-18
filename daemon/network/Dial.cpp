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

#include "Dial.h"

#include <boost/asio/cancellation_type.hpp>
#include <boost/asio/experimental/cancellation_condition.hpp>
#include <boost/asio/experimental/parallel_group.hpp>
#include <boost/asio/this_coro.hpp>

#include <exception>
#include <utility>

namespace network
{

namespace
{

/// Per-dial state shared by the attempts. They run on one executor thread (ExecutorPool), so it needs no lock.
/// Requires at least one attempt.
struct AttemptStagger
{
	AttemptStagger(Executor executor, size_t attempts, std::chrono::milliseconds attemptDelay)
		: delay(attemptDelay), started(attempts, attemptDelay == std::chrono::milliseconds::zero())
	{
		// The first attempt has no delay, so it never waits on its timer.
		started[0] = true;
		timers.reserve(attempts);
		for (size_t i = 0; i < attempts; ++i)
		{
			timers.emplace_back(executor);
		}
	}

	/// A failed address starts the lowest attempt still waiting, so the dial does not sit out the stagger.
	void ReleaseNext()
	{
		for (size_t i = 1; i < started.size(); ++i)
		{
			if (!started[i])
			{
				started[i] = true;
				timers[i].cancel();
				return;
			}
		}
	}

	std::chrono::milliseconds delay; // attempt i starts i x delay after the dial began
	std::vector<SteadyTimer> timers; // timers[i] wakes attempt i
	// True once attempt i may connect: its delay ran out, or a failure released it. Set before the attempt connects.
	std::vector<bool> started;
};

/// Waits out the stagger delay, then connects. A wait the group cancelled is Canceled; a release ends the wait early.
Awaitable<std::shared_ptr<Connection>> RunAttempt(Executor executor, const DialAttempt& attempt,
	tcp::endpoint endpoint, size_t index, std::shared_ptr<AttemptStagger> stagger)
{
	if (!stagger->started[index])
	{
		auto& timer = stagger->timers[index];
		timer.expires_after(stagger->delay * static_cast<int>(index));
		auto [ec] = co_await timer.async_wait(asio::as_tuple(asio::use_awaitable));
		if (ec && !stagger->started[index])
		{
			throw Error::Canceled;
		}
		stagger->started[index] = true;
	}
	// A release can be followed by the group's cancel before this resumes; a connect nobody waits for must not start.
	const auto state = co_await asio::this_coro::cancellation_state;
	if (state.cancelled() != asio::cancellation_type::none)
	{
		throw Error::Canceled;
	}

	auto connected = co_await attempt(executor, endpoint);
	if (connected.has_error())
	{
		// An attempt the group cancelled says nothing about its address, and a release now would start more connects.
		if ((co_await asio::this_coro::cancellation_state).cancelled() == asio::cancellation_type::none)
		{
			stagger->ReleaseNext();
		}
		throw connected.error();
	}
	co_return std::move(connected.value());
}

/// Lazy: the attempt is spawned only when the parallel group awaits it, so its stagger is measured from that moment.
auto StartAttempt(Executor executor, const DialAttempt& attempt, tcp::endpoint endpoint, size_t index,
	const std::shared_ptr<AttemptStagger>& stagger)
{
	return asio::co_spawn(executor, RunAttempt(executor, attempt, endpoint, index, stagger), asio::deferred);
}

using AttemptOp = decltype(StartAttempt(std::declval<Executor>(), std::declval<const DialAttempt&>(),
	std::declval<tcp::endpoint>(), size_t{}, std::declval<const std::shared_ptr<AttemptStagger>&>()));

Awaitable<Result<std::shared_ptr<Connection>>> ConnectOne(Executor executor, tcp::endpoint endpoint,
	Options options, std::shared_ptr<ssl::context> tls)
{
	auto connection = std::make_shared<Connection>(executor, std::move(options), std::move(tls));
	auto connected = co_await connection->ConnectTcp(endpoint);
	if (connected.has_error())
	{
		co_return connected.error();
	}
	co_return std::move(connection);
}

// RFC 8305 §5 races the TCP connects; TLS runs once, on the winner, so a loser never starts a handshake.
// A transport failure of the winner's handshake moves on to the other addresses; a verification failure does not.
// The handshake runs on the caller's executor, the one that owns the connection (DialConnector and HttpClient pass it).
// Each address gets its own connectTimeout: a black-holed TLS costs up to 2 x connectTimeout per address.
// Coroutine parameters must own their data: the frame outlives the caller's temporaries.
// cppcheck-suppress passedByValue
Awaitable<Result<std::shared_ptr<Connection>>> DialSecured(Executor executor, Endpoints endpoints, Options options,
	std::shared_ptr<ssl::context> tls, std::chrono::milliseconds attemptDelay)
{
	DialAttempt attempt = [options, tls](Executor attemptExecutor, tcp::endpoint endpoint)
	{
		return ConnectOne(attemptExecutor, endpoint, options, tls);
	};
	// Each round runs its own race, so the stagger restarts for the remaining addresses.
	for (;;)
	{
		auto winner = co_await detail::DialUsing(executor, endpoints, attempt, attemptDelay);
		if (winner.has_error())
		{
			co_return winner.error();
		}

		auto connection = std::move(winner.value());
		auto secured = co_await connection->Handshake();
		if (secured.has_value())
		{
			co_return connection;
		}
		const Error error = secured.error();
		const bool addressFault = error == Error::TlsHandshakeFailed || error == Error::Timeout || error == Error::ConnectionLost;
		if (!addressFault)
		{
			co_return error;
		}
		std::erase(endpoints, connection->Endpoint());
		if (endpoints.empty())
		{
			co_return error;
		}
	}
}

/// TLS errors win: another address will not fix a bad certificate, so they explain the failure best.
Error ChooseError(const std::vector<std::exception_ptr>& errors)
{
	Error chosen = Error::ConnectFailed;
	for (const auto& error : errors)
	{
		if (!error)
		{
			continue;
		}
		try
		{
			std::rethrow_exception(error);
		}
		catch (Error error)
		{
			if (error == Error::TlsVerifyFailed || error == Error::TlsHandshakeFailed)
			{
				return error;
			}
			// Other per-endpoint errors explain the dial failure no better than ConnectFailed.
			if (error == Error::Canceled || error == Error::Timeout)
			{
				chosen = error;
			}
		}
		catch (const boost::system::system_error& e)
		{
			if (e.code() == asio::error::operation_aborted)
			{
				return Error::Canceled;
			}
		}
	}
	return chosen;
}

}

namespace detail
{

// Coroutine parameters must own their data: the frame outlives the caller's temporaries.
// cppcheck-suppress passedByValue
Awaitable<Result<std::shared_ptr<Connection>>> DialUsing(Executor executor, Endpoints endpoints,
	DialAttempt attempt, std::chrono::milliseconds attemptDelay)
{
	if (endpoints.empty())
	{
		co_return Error::ConnectFailed;
	}

	auto stagger = std::make_shared<AttemptStagger>(executor, endpoints.size(), attemptDelay);
	std::vector<AttemptOp> attempts;
	attempts.reserve(endpoints.size());
	for (size_t i = 0; i < endpoints.size(); ++i)
	{
		attempts.push_back(StartAttempt(executor, attempt, endpoints[i], i, stagger));
	}

	// `attempts` is not used after the move.
	// cppcheck-suppress accessMoved
	auto [order, errors, connections] = co_await asio::experimental::make_parallel_group(std::move(attempts))
		.async_wait(asio::experimental::wait_for_one_success(), asio::use_awaitable);

	for (size_t index : order)
	{
		if (!errors[index])
		{
			co_return std::move(connections[index]);
		}
	}
	co_return ChooseError(errors);
}

}

Awaitable<Result<std::shared_ptr<Connection>>> Dial(Executor executor, Endpoints endpoints,
	// The coroutine frame outlives the caller's temporaries, so the options are owned by value.
	// cppcheck-suppress passedByValue
	Options options, std::shared_ptr<ssl::context> tls, std::chrono::milliseconds attemptDelay)
{
	co_return co_await DialSecured(executor, std::move(endpoints), std::move(options), std::move(tls), attemptDelay);
}

}
