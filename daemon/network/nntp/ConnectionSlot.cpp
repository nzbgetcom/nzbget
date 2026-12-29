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
	// A slot without explicit limits starts at two; the configured modes carry their own minimum.
	return std::min<size_t>(2, maxWindow);
}

} // namespace

ConnectionSlot::ConnectionSlot(size_t maxWindow) : ConnectionSlot(PipelineLimits{InitialWindow(maxWindow), maxWindow})
{
}

ConnectionSlot::ConnectionSlot(PipelineLimits limits) : m_pipeline(WindowBounds{limits.min, limits.max}) {}

Awaitable<SessionOutcome> ConnectionSlot::Open(Connector& connector, std::string_view username,
											   std::string_view password, std::chrono::milliseconds budget,
											   const std::function<void(size_t)>& onReceived)
{
	// The new session is built and authenticated before the commit; the commit below only
	// moves pointers, so a failure leaves the previous session untouched.
	try
	{
		auto opened = co_await OpenSession(connector, username, password, budget, onReceived);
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
	m_pipeline.Restart();
	co_return SessionOutcome{};
}

Awaitable<ConnectionSlot::GroupJoin> ConnectionSlot::EnsureGroup(std::string_view group)
{
	if (!m_client)
	{
		co_return GroupJoin{Error::InvalidState};
	}
	if (group == m_group)
	{
		co_return GroupJoin{};
	}
	auto joined = co_await m_client->JoinGroup(group);
	if (joined.has_error())
	{
		const Error error = joined.error();
		const bool lost = m_client->LostBeforeReply(error);
		if (error != Error::NntpNoSuchGroup)
		{
			Discard();
		}
		co_return GroupJoin{error, lost};
	}
	m_group = std::string(group);
	co_return GroupJoin{};
}

void ConnectionSlot::Discard() noexcept
{
	m_client.reset();
	m_group.clear();
	m_pipeline.Restart();
}

} // namespace network::nntp
