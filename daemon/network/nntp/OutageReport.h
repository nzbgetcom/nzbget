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

#ifndef NETWORK_NNTP_OUTAGE_REPORT_H
#define NETWORK_NNTP_OUTAGE_REPORT_H

#include <cstdint>
#include <string>

#include "Error.h"
#include "Reply.h"
#include "ServerOutageLog.h"
#include "SessionOpener.h"

namespace network::nntp
{

// The log lines of server outages: one per new cause, not one per retry.

/// A dial that was refused or failed.
void ReportConnectFailure(ServerOutageLog& outages, int64_t retryInterval, const ServerCheck& server,
						  const SessionOutcome& failure);
/// An open session that failed before it answered for an article.
void ReportSessionFailure(ServerOutageLog& outages, int64_t retryInterval, const std::string& server, Error error,
						  const ServerReply& reply);
/// A success that ends an outage, if there was one.
void ReportRecovery(ServerOutageLog& outages, const ServerCheck& server);

} // namespace network::nntp

#endif // NETWORK_NNTP_OUTAGE_REPORT_H
