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

#include "ConnectionSlot.h"

#include <algorithm>
#include <new>

namespace network::nntp
{

namespace
{

constexpr size_t InitialWindow(size_t maxWindow) noexcept
{
	// A pipelined slot starts at window two and follows the measured wire timing; a sequential slot stays at one.
	return std::min<size_t>(2, maxWindow);
}

} // namespace

ConnectionSlot::ConnectionSlot(size_t maxWindow) : ConnectionSlot(PipelineLimits{InitialWindow(maxWindow), maxWindow})
{
}

ConnectionSlot::ConnectionSlot(PipelineLimits limits) : m_pipeline(limits.min, limits.max) {}

Awaitable<SessionOutcome> ConnectionSlot::Open(Connector& connector, std::string_view username,
											   std::string_view password, std::chrono::milliseconds budget)
{
	// The new session is built and authenticated before the commit; the commit below only
	// moves pointers, so a failure leaves the previous session untouched.
	try
	{
		auto opened = co_await OpenSession(connector, username, password, budget);
		if (!opened.Ok())
		{
			// Ok() here would read as success although no client was opened; Handshake always sets an error.
			if (opened.outcome.Ok())
			{
				opened.outcome.error = Error::NntpUnexpectedResponse;
			}
			co_return std::move(opened.outcome);
		}
		m_client = std::move(opened.client);
	}
	catch (const std::bad_alloc&)
	{
		co_return SessionOutcome{Phase::Connect, Error::ResourceExhausted};
	}
	m_group.clear();
	co_return SessionOutcome{};
}

Awaitable<Result<void>> ConnectionSlot::EnsureGroup(std::string_view group, bool* lostBeforeReply)
{
	if (lostBeforeReply)
	{
		*lostBeforeReply = false;
	}
	if (!m_client)
	{
		co_return Error::InvalidState;
	}
	if (group == m_group)
	{
		co_return Result<void>{};
	}
	auto joined = co_await m_client->JoinGroup(group);
	if (joined.has_error())
	{
		if (lostBeforeReply)
		{
			*lostBeforeReply = m_client->LostBeforeReply(joined.error());
		}
		if (joined.error() != Error::NntpNoSuchGroup)
		{
			Discard();
		}
		co_return joined.error();
	}
	m_group = std::string(group);
	co_return Result<void>{};
}

void ConnectionSlot::Discard() noexcept
{
	m_client.reset();
	m_group.clear();
	m_pipeline.Restart();
}

} // namespace network::nntp
