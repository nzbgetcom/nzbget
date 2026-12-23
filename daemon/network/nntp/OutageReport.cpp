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

#include <chrono>

#include "Log.h"
#include "OutageReport.h"
#include "ServerGate.h"

namespace network::nntp
{

// Credential and TLS failures are errors: retrying
// cannot fix them until the configuration changes.
void ReportConnectFailure(ServerOutageLog& outages, int64_t retryInterval, const ServerCheck& server,
						  const SessionOutcome& failure)
{
	if (!outages.RecordFailure(server.name, failure.error, ServerOutageLog::Clock::now()))
	{
		return;
	}
	const ServerReply reply = OwnReply(failure.code, failure.text);
	const bool connectionLimit = IsConnectionLimitReply(reply);
	const bool configFault =
		!connectionLimit && (failure.error == Error::NntpAuthRequired || failure.error == Error::NntpAuthRejected ||
							 failure.error == Error::NntpEncryptionRequired ||
							 failure.error == Error::TlsVerifyFailed || IsLoginFailureReply(reply));
	const std::string message = failure.Describe(server.name, server.host);
	if (configFault)
	{
		error("%s; retrying in up to %i sec", message.c_str(), (int)(retryInterval * ServerGate::MAX_BACKOFF));
	}
	else
	{
		warn("%s; retrying in up to %i sec", message.c_str(), (int)(retryInterval * ServerGate::MAX_BACKOFF));
	}
}

// A lost connection is only a detail line; a refusal that needs the user is an error, once per outage.
void ReportSessionFailure(ServerOutageLog& outages, int64_t retryInterval, const std::string& server, Error error,
						  const ServerReply& reply)
{
	const std::string detailText = ReplyDetail(reply, error);
	const int wait = static_cast<int>(retryInterval * ServerGate::MAX_BACKOFF);
	if (error == Error::NntpAuthRequired || error == Error::NntpAuthRejected)
	{
		if (outages.RecordFailure(server, error, ServerOutageLog::Clock::now()))
		{
			::error("Server %s refused the request: %s; retrying in up to %i sec", server.c_str(), detailText.c_str(),
					wait);
		}
	}
	else
	{
		detail("Connection to %s failed: %s", server.c_str(), detailText.c_str());
	}
}

void ReportRecovery(ServerOutageLog& outages, const ServerCheck& server)
{
	const auto ended = outages.RecordSuccess(server.name, ServerOutageLog::Clock::now());
	if (!ended)
	{
		return;
	}
	info("Server %s (%s) is reachable again after %lld sec, %d failed attempts", server.name.c_str(),
		 server.host.c_str(), (long long)std::chrono::duration_cast<std::chrono::seconds>(ended->length).count(),
		 ended->failures);
}

} // namespace network::nntp
