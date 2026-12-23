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

#ifndef NETWORK_NNTP_SERVER_CHECKER_H
#define NETWORK_NNTP_SERVER_CHECKER_H

#include <atomic>
#include <memory>
#include <mutex>

#include "Async.h"
#include "Network.h"
#include "LeaseRegistry.h"
#include "SessionOpener.h"

namespace network::nntp
{

/// Checks one server on an executor of its own. The check is registered as a lease, so Stop() cancels it and waits.
class ServerChecker
{
public:
	ServerChecker(async::ExecutorPool& executors, const std::unique_ptr<ConnectorFactory>& connectors, std::mutex& mutex,
				  const std::atomic<bool>& stopped, LeaseRegistry& running);

	/// Opens a session and asks for a random article: a healthy server answers 430 or 451 for the missing article,
	/// or 222 (220 for a sent article). A 500 to BODY is retried with ARTICLE.
	SessionOutcome Check(ServerCheck check);

private:
	Awaitable<SessionOutcome> Probe(ServerCheck check);

	async::ExecutorPool& m_executors;
	const std::unique_ptr<ConnectorFactory>& m_connectors;
	std::mutex& m_mutex;
	const std::atomic<bool>& m_stopped; // written under m_mutex by the owner
	LeaseRegistry& m_running;			// guarded by m_mutex
};

} // namespace network::nntp

#endif // NETWORK_NNTP_SERVER_CHECKER_H
