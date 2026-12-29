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

#include <boost/system/system_error.hpp>

#include <format>
#include <random>

#include "Reply.h"
#include "ServerChecker.h"

namespace network::nntp
{

ServerChecker::ServerChecker(async::ExecutorPool& executors, const std::unique_ptr<ConnectorFactory>& connectors,
							 std::mutex& mutex, const std::atomic<bool>& stopped, LeaseRegistry& running)
	: m_executors(executors), m_connectors(connectors), m_mutex(mutex), m_stopped(stopped), m_running(running)
{
}

SessionOutcome ServerChecker::Check(ServerCheck check)
{
	auto signal = std::make_shared<asio::cancellation_signal>();
	auto executor = m_executors.Next();
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		if (m_stopped)
		{
			return SessionOutcome{Phase::Connect, Error::Canceled, 0, {}};
		}
		m_running.Add(signal.get(), Running{signal, executor, LeaseKind::Check, {}, false});
	}
	// Declared after the registration, so the check unregisters even if spawning it throws.
	LeaseRegistry::Scoped registration{m_mutex, m_running, signal.get()};

	auto future = asio::co_spawn(executor, Probe(std::move(check)),
								 asio::bind_cancellation_slot(signal->slot(), asio::use_future));
	try
	{
		return future.get();
	}
	catch (const std::bad_alloc&)
	{
		return SessionOutcome{Phase::Connect, Error::ResourceExhausted, 0, {}};
	}
	catch (const boost::system::system_error& error)
	{
		// A stop reaches the check as operation_aborted when its coroutine resumes; it maps like the job path does.
		return SessionOutcome{Phase::Connect, FromAsio(error.code()), 0, {}};
	}
	catch (...)
	{
		return SessionOutcome{Phase::Connect, Error::Unknown, 0, {}};
	}
}

Awaitable<SessionOutcome> ServerChecker::Probe(ServerCheck check)
{
	{
		// Stop() can run between the registration in Check and this coroutine starting.
		// Its cancellation would then be emitted before the slot exists and be lost.
		std::lock_guard<std::mutex> lock(m_mutex);
		if (m_stopped)
		{
			co_return SessionOutcome{Phase::Connect, Error::Canceled, 0, {}};
		}
	}

	auto executor = co_await asio::this_coro::executor;

	auto connector = m_connectors->Make(check, executor);
	if (connector.has_error())
	{
		co_return SessionOutcome{Phase::Connect, connector.error(), 0, {}};
	}
	auto opened = co_await OpenSession(*connector.value(), check.username, check.password, DialBudget(check), {});
	if (!opened.Ok())
	{
		co_return opened.outcome;
	}

	// A random id that cannot exist, so a healthy server answers 430 (or 451 for a removed article).
	std::mt19937_64 random{std::random_device{}()};
	const std::string messageId = std::format("<nzbget-check-{:016x}@nzbget.com>", random());
	auto reply = co_await opened.client->Command("BODY ", messageId);
	if (reply.has_error())
	{
		co_return SessionOutcome{Phase::Probe, reply.error(), 0, {}};
	}
	int code = reply.value().code;
	if (code == 500)
	{
		// BODY is mandatory in RFC 3977, but some servers omit it; ARTICLE proves the same route works.
		auto articleReply = co_await opened.client->Command("ARTICLE ", messageId);
		if (articleReply.has_error())
		{
			co_return SessionOutcome{Phase::Probe, articleReply.error(), 0, {}};
		}
		code = articleReply.value().code;
		if (code == 220 || code == 430 || code == 451)
		{
			co_return SessionOutcome{};
		}
		const StatusLine& status = articleReply.value();
		const Reply classified = Classify(status);
		const Error error = classified.error == Error::None ? Error::NntpUnexpectedResponse : classified.error;
		co_return SessionOutcome{Phase::Probe, error, classified.code, std::string(classified.text)};
	}
	if (code == 222 || code == 430 || code == 451)
	{
		co_return SessionOutcome{};
	}
	const StatusLine& status = reply.value();
	const Reply classified = Classify(status);
	const Error error = classified.error == Error::None ? Error::NntpUnexpectedResponse : classified.error;
	co_return SessionOutcome{Phase::Probe, error, classified.code, std::string(classified.text)};
}

} // namespace network::nntp
