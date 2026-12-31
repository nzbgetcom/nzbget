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

#include <algorithm>
#include <exception>
#include <new>
#include <utility>

#include "SocketTransport.h"
#include "StreamConnector.h"
#include "TlsTransport.h"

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
Awaitable<DialedTransport> RunAttempt(Executor executor, const DialAttempt& attempt,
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
	co_return DialedTransport{std::move(connected.value()), endpoint};
}

using Deadline = std::optional<std::chrono::steady_clock::time_point>;

/// Bounds options.connectTimeout by the remaining deadline; false when the deadline has passed.
bool ApplyBudget(Options& options, Deadline deadline)
{
	if (!deadline)
	{
		return true;
	}
	const auto remaining = *deadline - std::chrono::steady_clock::now();
	if (remaining <= std::chrono::steady_clock::duration::zero())
	{
		return false;
	}
	options.connectTimeout = std::chrono::ceil<std::chrono::milliseconds>(remaining);
	return true;
}

Awaitable<Result<std::shared_ptr<Transport>>> ConnectWithBudget(Executor executor, tcp::endpoint endpoint,
	StreamConnector& connector, Options options, Deadline deadline)
{
	if (!ApplyBudget(options, deadline))
	{
		co_return Error::Timeout;
	}
	co_return co_await connector.Connect(executor, endpoint, std::move(options));
}

/// Lazy: the attempt is spawned only when the parallel group awaits it, so its stagger is measured from that moment.
auto StartAttempt(Executor executor, const DialAttempt& attempt, tcp::endpoint endpoint, size_t index,
	std::shared_ptr<AttemptStagger> stagger)
{
	return asio::co_spawn(executor, RunAttempt(executor, attempt, endpoint, index, std::move(stagger)), asio::deferred);
}

using AttemptOp = decltype(StartAttempt(std::declval<Executor>(), std::declval<const DialAttempt&>(),
	std::declval<tcp::endpoint>(), size_t{}, std::declval<std::shared_ptr<AttemptStagger>>()));

// RFC 8305 §5 races raw connects; TLS runs once, on the winner, on the caller's executor. One connectTimeout budget
// covers the race and all retry rounds; a handshake transport failure moves to the next address, a verification
// failure does not. A connectTimeout <= 0 is unlimited.
// Coroutine parameters own their data: the frame outlives the caller's temporaries.
Awaitable<Result<DialedTransport>> DialSecured(Executor executor, Endpoints endpoints, StreamConnector& connector,
	// cppcheck-suppress passedByValue
	Options options, std::shared_ptr<ssl::context> tls, std::chrono::milliseconds attemptDelay)
{
	const Deadline deadline = options.connectTimeout > std::chrono::milliseconds::zero()
		? Deadline{std::chrono::steady_clock::now() + options.connectTimeout}
		: std::nullopt;
	// Each round runs its own race, so the stagger restarts for the remaining addresses.
	for (;;)
	{
		Options roundOptions = options;
		DialAttempt attempt = [&connector, roundOptions, deadline](Executor attemptExecutor,
			tcp::endpoint endpoint)
		{
			return ConnectWithBudget(attemptExecutor, endpoint, connector, roundOptions, deadline);
		};
		auto winner = co_await detail::DialUsing(executor, endpoints, attempt, attemptDelay);
		if (winner.has_error())
		{
			co_return winner.error();
		}

		DialedTransport dialed = std::move(winner.value());
		if (!tls)
		{
			co_return std::move(dialed);
		}

		Options handshakeOptions = options;
		if (!ApplyBudget(handshakeOptions, deadline))
		{
			std::erase(endpoints, dialed.endpoint);
			if (endpoints.empty())
			{
				co_return Error::Timeout;
			}
			continue;
		}

		if (!dialed.transport)
		{
			co_return Error::ConnectFailed;
		}
		// The connector may return a transport that cannot hand over a raw socket for TLS.
		auto socket = dialed.transport->ReleaseSocket();
		if (!socket || !socket->is_open())
		{
			co_return Error::ConnectFailed;
		}
		std::shared_ptr<TlsTransport> secured;
		try
		{
			secured = std::make_shared<TlsTransport>(executor, handshakeOptions, tls, std::move(*socket));
		}
		catch (...)
		{
			co_return Error::ConnectFailed;
		}
		auto handshake = co_await secured->Handshake();
		if (handshake.has_value())
		{
			co_return DialedTransport{std::move(secured), dialed.endpoint};
		}
		const Error error = handshake.error();
		if (!detail::IsAddressFailure(error))
		{
			co_return error;
		}
		std::erase(endpoints, dialed.endpoint);
		if (endpoints.empty())
		{
			co_return error;
		}
	}
}

}

namespace detail
{

bool IsAddressFailure(Error error) noexcept
{
	return error == Error::ConnectFailed || error == Error::TlsHandshakeFailed || error == Error::Timeout
		|| error == Error::ConnectionLost;
}

Error ChooseError(const std::vector<std::exception_ptr>& errors)
{
	const auto rank = [](Error error)
	{
		switch (error)
		{
			case Error::TlsVerifyFailed:
			case Error::TlsHandshakeFailed:
			case Error::ServerNameFailed:
			case Error::LocalFailure:
			case Error::HttpProxyAuthentication:
			case Error::HttpForbidden:
			case Error::HttpBadRequest:
			case Error::HttpServerError:
			case Error::HttpUnexpectedResponse:
			case Error::ProtocolViolation:
			case Error::MessageTooLarge:
				return 4;
			case Error::Canceled:
				return 3;
			case Error::Timeout:
				return 2;
			case Error::ResourceExhausted:
				return 1;
			default:
				return 0;
		}
	};

	Error chosen = Error::ConnectFailed;
	int chosenRank = 0;
	const auto consider = [&](Error error)
	{
		const int errorRank = rank(error);
		if (errorRank > chosenRank)
		{
			chosenRank = errorRank;
			chosen = error;
		}
	};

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
			consider(error);
		}
		catch (const boost::system::system_error& e)
		{
			consider(FromAsio(e.code()));
		}
		catch (const std::bad_alloc&)
		{
			consider(Error::ResourceExhausted);
		}
		catch (...)
		{
			consider(Error::LocalFailure);
		}
	}
	return chosen;
}

// Coroutine parameters must own their data: the frame outlives the caller's temporaries.
// cppcheck-suppress passedByValue
Awaitable<Result<DialedTransport>> DialUsing(Executor executor, Endpoints endpoints,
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
	auto [order, errors, dialed] = co_await asio::experimental::make_parallel_group(std::move(attempts))
		.async_wait(asio::experimental::wait_for_one_success(), asio::use_awaitable);

	for (size_t index : order)
	{
		if (!errors[index])
		{
			co_return std::move(dialed[index]);
		}
	}
	co_return detail::ChooseError(errors);
}

}

Awaitable<Result<DialedTransport>> Dial(Executor executor, Endpoints endpoints, StreamConnector& connector,
	// cppcheck-suppress passedByValue
	Options options, std::shared_ptr<ssl::context> tls, std::chrono::milliseconds attemptDelay)
{
	co_return co_await DialSecured(executor, std::move(endpoints), connector, std::move(options), std::move(tls),
		attemptDelay);
}

Awaitable<Result<DialedTransport>> Dial(Executor executor, Endpoints endpoints,
	// cppcheck-suppress passedByValue
	Options options, std::shared_ptr<ssl::context> tls, std::chrono::milliseconds attemptDelay)
{
	DirectStreamConnector connector;
	co_return co_await Dial(executor, std::move(endpoints), connector, std::move(options), std::move(tls),
		attemptDelay);
}

}
