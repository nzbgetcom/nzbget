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

#ifndef NETWORK_NNTP_ATTEMPT_HOST_H
#define NETWORK_NNTP_ATTEMPT_HOST_H

#include <optional>

#include "ArticleFetcher.h"
#include "LeaseState.h"
#include "PipelineWindow.h"
#include "SessionOpener.h"

namespace network::nntp
{

/// Operations an article attempt needs from its owner. Each method takes the lock it needs itself; Run holds none.
/// Called on the lease coroutine.
class AttemptHost
{
public:
	virtual ~AttemptHost() = default;

	/// Takes the next queued article this lease may serve and appends it to lease.members. False when none fits.
	virtual bool Claim(LeaseState& lease) = 0;
	/// Settles the lease's oldest article: publishes it or requeues it. Called once its sink is closed.
	virtual void Finish(LeaseState& lease) = 0;
	virtual void DialRefused(LeaseState& lease, const SessionOutcome& outcome) = 0;
	/// An open session failed before it answered for an article: the server is paced like one that refused a dial.
	virtual void ServerFailed(LeaseState& lease, Error error, const ServerReply& reply) = 0;
	/// An open session was lost: the re-dial counts as a dial start.
	virtual void RedialStarted(LeaseState& lease) = 0;
	/// The probe of a dial or of a reused session ends.
	virtual void ProbeEnded(LeaseState& lease, bool dialed) = 0;
	virtual std::optional<PipelineMode> PipeliningRefused(int serverId) = 0;
	/// A fetch of the server got a pipelined article and no refusal.
	virtual void PipeliningAccepted(int serverId) = 0;
	/// True when the server was marked as not supporting BODY.
	virtual bool BodyUnsupported(int serverId) = 0;
	/// Records that the server rejected BODY; returns true the first time it is recorded.
	virtual bool BodyRejected(int serverId) = 0;
	virtual void PostPump() = 0;
	/// Decides the undecided articles after a cancel: the articles of cancelled files (and all on Stop) are reported
	/// Canceled; the rest were not attempted and are requeued without charge.
	virtual void Canceled(LeaseState& lease, const ArticleReport& report) = 0;
};

} // namespace network::nntp

#endif // NETWORK_NNTP_ATTEMPT_HOST_H
