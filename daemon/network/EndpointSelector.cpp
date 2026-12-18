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

#include "EndpointSelector.h"

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/experimental/cancellation_condition.hpp>
#include <boost/asio/experimental/parallel_group.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_awaitable.hpp>

#include <exception>
#include <utility>

namespace network
{

namespace
{

using Book = WinnerBook;

Awaitable<Result<EndpointSelector::Dialed>> DialToEndpoint(Executor executor, Endpoints endpoints, Options options,
	std::shared_ptr<ssl::context> tls, std::chrono::milliseconds attemptDelay)
{
	auto dialed = co_await Dial(executor, std::move(endpoints), std::move(options), std::move(tls), attemptDelay);
	if (dialed.has_error())
	{
		co_return dialed.error();
	}
	auto connection = std::move(dialed.value());
	const auto endpoint = connection->Endpoint();
	co_return EndpointSelector::Dialed{std::move(connection), endpoint};
}

/// One candidate of the initial probe: a complete dial (TCP and TLS) to a single endpoint.
Awaitable<EndpointSelector::Dialed> DialOneEndpoint(Executor executor, const EndpointSelector::Dialer& dialer,
	tcp::endpoint endpoint, Options options, std::shared_ptr<ssl::context> tls)
{
	auto dialed = co_await dialer(executor, Endpoints{endpoint}, std::move(options), std::move(tls),
		std::chrono::milliseconds::zero());
	if (dialed.has_error())
	{
		throw dialed.error();
	}
	co_return std::move(dialed.value());
}

auto StartEndpointProbe(Executor executor, const EndpointSelector::Dialer& dialer, tcp::endpoint endpoint,
	Options options, std::shared_ptr<ssl::context> tls)
{
	return asio::co_spawn(executor, DialOneEndpoint(executor, dialer, endpoint, std::move(options), std::move(tls)),
		asio::deferred);
}

using EndpointProbeOp = decltype(StartEndpointProbe(std::declval<Executor>(),
	std::declval<const EndpointSelector::Dialer&>(), std::declval<tcp::endpoint>(),
	std::declval<Options>(), std::declval<std::shared_ptr<ssl::context>>()));

Error ChooseProbeError(const std::vector<std::exception_ptr>& errors)
{
	Error chosen = Error::ConnectFailed;
	for (const auto& failure : errors)
	{
		if (!failure)
		{
			continue;
		}
		try
		{
			std::rethrow_exception(failure);
		}
		catch (Error error)
		{
			if (error == Error::TlsVerifyFailed || error == Error::TlsHandshakeFailed)
			{
				return error;
			}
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

struct EndpointSelector::Decision
{
	enum class Kind
	{
		Degraded, // closed: the staggered race, the book is not used
		Use,      // a winner is known: dial it alone
		Probe,    // nothing known and no flight: race every endpoint
		Wait      // another probe is in flight: wait for its outcome
	};

	Kind kind;
	tcp::endpoint winner;
	uint64_t generation;
	std::shared_ptr<Waiter> waiter; // registered on the strand with the decision, so no outcome can slip past it
};

struct EndpointSelector::Waiter
{
	explicit Waiter(Executor executor) : timer(executor) {}

	SteadyTimer timer;
	std::optional<Error> probeError; // set when the probe failed; empty when it succeeded or was abandoned
	bool woken{false}; // set on the strand before the wait starts, so an early outcome is not waited out
};

/// Ends a probe that did not reach EndProbeNow or RecordNow itself, so its waiters are not left until the flight expires.
class EndpointSelector::ProbeGuard
{
public:
	ProbeGuard(EndpointSelector& selector, Key key) : m_selector(selector), m_key(std::move(key)) {}
	ProbeGuard(const ProbeGuard&) = delete;
	ProbeGuard& operator=(const ProbeGuard&) = delete;

	~ProbeGuard()
	{
		if (!m_settled)
		{
			// A failed post leaves the flight to its expiry, which is the backstop; nothing may throw from here.
			try
			{
				EndProbe(std::nullopt);
			}
			catch (...)
			{
			}
		}
	}

	void Settle(Error error)
	{
		m_settled = true;
		EndProbe(error);
	}

	void Record(tcp::endpoint winner)
	{
		m_settled = true;
		asio::post(m_selector.m_strand, [selector = &m_selector, key = m_key, winner] { selector->RecordNow(key, winner); });
	}

private:
	void EndProbe(std::optional<Error> probeError)
	{
		asio::post(m_selector.m_strand, [selector = &m_selector, key = m_key, probeError] { selector->EndProbeNow(key, probeError); });
	}

	EndpointSelector& m_selector;
	Key m_key;
	bool m_settled{false};
};

EndpointSelector::EndpointSelector(Strand strand) : EndpointSelector(std::move(strand), DialToEndpoint)
{
}

EndpointSelector::EndpointSelector(Strand strand, Dialer dialer) : m_strand(std::move(strand)), m_dialer(std::move(dialer))
{
}

Awaitable<Result<std::shared_ptr<Connection>>> EndpointSelector::Connect(Executor executor, uint16_t port,
	Endpoints endpoints, Options options, std::shared_ptr<ssl::context> tls)
{
	// One candidate has nothing to choose, so the book is bypassed and nothing is recorded.
	if (endpoints.size() <= 1)
	{
		auto dialed = co_await m_dialer(executor, std::move(endpoints), std::move(options), std::move(tls),
			std::chrono::milliseconds::zero());
		if (dialed.has_error())
		{
			co_return dialed.error();
		}
		co_return std::move(dialed.value().connection);
	}

	Key key{options.host, port, options.ipVersion};
	for (;;)
	{
		auto decision = co_await asio::co_spawn(m_strand, DecideOnStrand(key), asio::use_awaitable);
		switch (decision.kind)
		{
		case Decision::Kind::Degraded:
		{
			auto dialed = co_await m_dialer(executor, endpoints, options, tls, ATTEMPT_DELAY);
			if (dialed.has_error())
			{
				co_return dialed.error();
			}
			co_return std::move(dialed.value().connection);
		}
		case Decision::Kind::Use:
		{
			auto dialed = co_await m_dialer(executor, Endpoints{decision.winner}, options, tls,
				std::chrono::milliseconds::zero());
			if (!dialed.has_error())
			{
				co_return std::move(dialed.value().connection);
			}
			// A cancel or a verification failure says nothing against the winner; a transport failure does.
			if (dialed.error() == Error::Canceled || dialed.error() == Error::TlsVerifyFailed)
			{
				co_return dialed.error();
			}
			asio::post(m_strand, [this, key, generation = decision.generation] { ForgetNow(key, generation); });
			continue;
		}
		case Decision::Kind::Probe:
		{
			ProbeGuard probe(*this, key);
			std::vector<EndpointProbeOp> attempts;
			attempts.reserve(endpoints.size());
			for (const auto& endpoint : endpoints)
			{
				attempts.push_back(StartEndpointProbe(executor, m_dialer, endpoint, options, tls));
			}
			auto [order, errors, dialed] = co_await asio::experimental::make_parallel_group(std::move(attempts))
				.async_wait(asio::experimental::wait_for_one_success(), asio::use_awaitable);
			for (size_t index : order)
			{
				if (!errors[index])
				{
					probe.Record(dialed[index].endpoint);
					co_return std::move(dialed[index].connection);
				}
			}
			const Error error = ChooseProbeError(errors);
			// A cancelled probe is left unsettled: the guard hands it to the waiters, who take over.
			if (error != Error::Canceled)
			{
				probe.Settle(error);
			}
			co_return error;
		}
		case Decision::Kind::Wait:
		{
			auto probeError = co_await asio::co_spawn(m_strand, WaitOnStrand(key, decision.waiter), asio::use_awaitable);
			if (probeError)
			{
				co_return *probeError;
			}
			continue;
		}
		}
	}
}

void EndpointSelector::Close() noexcept
{
	m_closed.store(true, std::memory_order_release);
	try
	{
		asio::post(m_strand, [this] { WakeAllNow(); });
	}
	catch (...)
	{
		// Waiters then wake at their flight expiry, which is still bounded.
	}
}

Awaitable<EndpointSelector::Decision> EndpointSelector::DecideOnStrand(Key key)
{
	if (m_closed.load(std::memory_order_acquire))
	{
		co_return Decision{Decision::Kind::Degraded, {}, 0};
	}
	const auto& [host, port, version] = key;
	const auto now = Book::Clock::now();
	if (const auto known = m_winners.Find(host, port, version, now))
	{
		co_return Decision{Decision::Kind::Use, known->winner, known->generation};
	}
	if (m_winners.BeginProbe(host, port, version, now))
	{
		co_return Decision{Decision::Kind::Probe, {}, 0, nullptr};
	}
	auto waiter = std::make_shared<Waiter>(co_await asio::this_coro::executor);
	m_waiters[key].push_back(waiter);
	co_return Decision{Decision::Kind::Wait, {}, 0, waiter};
}

Awaitable<std::optional<Error>> EndpointSelector::WaitOnStrand(Key key, std::shared_ptr<Waiter> waiter)
{
	if (!waiter->woken)
	{
		waiter->timer.expires_after(Book::FLIGHT_EXPIRY);
		co_await waiter->timer.async_wait(asio::as_tuple(asio::use_awaitable));
	}

	// A wake-up has already removed the waiter; a flight expiry has not, so it is removed here.
	if (const auto it = m_waiters.find(key); it != m_waiters.end())
	{
		std::erase(it->second, waiter);
		if (it->second.empty())
		{
			m_waiters.erase(it);
		}
	}
	co_return waiter->probeError;
}

void EndpointSelector::EndProbeNow(const Key& key, std::optional<Error> probeError)
{
	const auto& [host, port, version] = key;
	m_winners.EndProbe(host, port, version);
	WakeWaiters(key, probeError);
}

void EndpointSelector::RecordNow(const Key& key, tcp::endpoint winner)
{
	const auto& [host, port, version] = key;
	m_winners.RecordWinner(host, port, version, winner, Book::Clock::now());
	WakeWaiters(key, std::nullopt);
}

void EndpointSelector::ForgetNow(const Key& key, uint64_t generation)
{
	const auto& [host, port, version] = key;
	m_winners.Invalidate(host, port, version, generation);
}

void EndpointSelector::WakeWaiters(const Key& key, std::optional<Error> probeError)
{
	const auto it = m_waiters.find(key);
	if (it == m_waiters.end())
	{
		return;
	}
	auto waiters = std::move(it->second);
	m_waiters.erase(it);
	for (const auto& waiter : waiters)
	{
		waiter->probeError = probeError;
		waiter->woken = true;
		waiter->timer.cancel();
	}
}

void EndpointSelector::WakeAllNow()
{
	while (!m_waiters.empty())
	{
		const Key key = m_waiters.begin()->first;
		WakeWaiters(key, std::nullopt);
	}
}

}
