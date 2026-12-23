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

#ifndef NETWORK_NNTP_LEASE_STATE_H
#define NETWORK_NNTP_LEASE_STATE_H

#include <deque>
#include <memory>

#include "Async.h"
#include "ArticleFetcher.h"
#include "ArticleQueue.h"
#include "ArticleSettle.h"
#include "ArticleSink.h"
#include "NntpDispatcher.h"
#include "NntpSlot.h"
#include "Reply.h"
#include "SessionOpener.h"

namespace network::nntp
{

// One article of a lease, from claim until settled. sink exists once sent; decided means the attempt settled it.
// An undecided article is still in flight or not sent, and the session's error decides it.
struct Member
{
	Pending pending;
	std::unique_ptr<ArticleSink> sink;
	std::shared_ptr<ArticleSettle> settle; // set with the sink; a finished article is published once it settles
	ArticleReport report;
	Outcome outcome{Outcome::Disconnected};
	bool decided{false};
};

// State of one lease, shared by the coroutine and the completion handler that finishes it on the control executor.
struct LeaseState
{
	// Claimed articles that have not settled, in claim (send) order: the server settles them in that order too, so the
	// article that settles is always the front one.
	std::deque<Member> members;
	ServerCheck connect; // copied under m_mutex at StartLease, so the lease never reads m_serverConfigs
	NntpSlot slot;
	asio::cancellation_signal* key{nullptr}; // m_running entry
	int serverId{0};
	// Dial leases start with no members and take their first article once the connection is open.
	Reservation reservation;
	bool claimed{false}; // the lease has claimed an article; from then on it serves that article's group
	// The server refused a command (a pipelined request or a lone BODY it may not support): the session takes no more
	// articles, so the refused ones wait in the queue for the next lease.
	bool pipelineRefused{false};
};

inline ArticleReport ReportOf(ArticleOutcome outcome, Error error)
{
	ArticleReport report;
	report.outcome = outcome;
	report.error = error;
	return report;
}

inline ArticleReport CanceledReport() { return ReportOf(ArticleOutcome::Canceled, Error::Canceled); }

// A refusal (Refused: a pipelined command, or a lone BODY the server may not support) is not charged: its article
// was not executed. A cancel is not charged either: the owner asked for it. A 501 fails its article.
inline Outcome ClassifyReport(const ArticleReport& report)
{
	switch (report.outcome)
	{
		case ArticleOutcome::Ok:
			return Outcome::Finished;
		case ArticleOutcome::NotFound:
			return Outcome::NotFound;
		case ArticleOutcome::Failed:
			if (IsConnectionLimitReply(report.reply))
			{
				return Outcome::ConnectionLimited;
			}
			return report.error == network::Error::CrcMismatch || report.error == network::Error::ArticleMismatch
					   ? Outcome::Rejected
					   : Outcome::Failed;
		case ArticleOutcome::Refused:
			return Outcome::NotAttempted;
		case ArticleOutcome::Pending:
			if (IsConnectionLimitReply(report.reply))
			{
				return Outcome::ConnectionLimited;
			}
			return Outcome::Disconnected;
		case ArticleOutcome::Canceled:
			return Outcome::NotAttempted;
	}
	return Outcome::Disconnected;
}

// The first undecided article takes outcome and report, the ones behind it were not attempted.
inline void DecideUndecided(std::deque<Member>& members, Outcome outcome, const ArticleReport& report)
{
	// A cancel reaches every undecided article: none of them may be requeued.
	const bool canceled = report.IsCanceled();
	bool first = true;
	for (Member& member : members)
	{
		if (member.decided)
		{
			continue;
		}
		member.decided = true;
		member.outcome = first ? outcome : Outcome::NotAttempted;
		member.report = first || canceled ? report : ArticleReport{};
		first = false;
	}
}

} // namespace network::nntp

#endif // NETWORK_NNTP_LEASE_STATE_H
