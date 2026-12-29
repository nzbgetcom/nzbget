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

#ifndef NETWORK_NNTP_CONNECTION_SLOT_H
#define NETWORK_NNTP_CONNECTION_SLOT_H

#include <memory>
#include <string>
#include <string_view>

#include "ArticleDecoder.h"
#include "NntpClient.h"
#include "PipelineWindow.h"
#include "SessionOpener.h"

namespace network::nntp
{

/// One connection with its client, decoder, pipeline and selected group. The slot is
/// confined to one executor; only NntpClient::Abort() may be called from another thread.
/// Not copyable or movable.
class ConnectionSlot
{
public:
	// A slot without limits is sequential; NntpComponent passes the limits derived from Server.Mode.
	static constexpr size_t DEFAULT_MAX_WINDOW = 1;

	explicit ConnectionSlot(size_t maxWindow = DEFAULT_MAX_WINDOW);
	explicit ConnectionSlot(PipelineLimits limits);

	ConnectionSlot(const ConnectionSlot&) = delete;
	ConnectionSlot& operator=(const ConnectionSlot&) = delete;

	/// Opens and authenticates a session through the connector. Success replaces the previous
	/// session and clears the selected group; failure keeps the previous session and returns the
	/// server's own answer. Must not run while a request is in flight on this slot. onReceived reports every byte the
	/// session reads, from the greeting on.
	Awaitable<SessionOutcome> Open(Connector& connector, std::string_view username, std::string_view password,
								   std::chrono::milliseconds budget, const std::function<void(size_t)>& onReceived);

	/// Selects the group unless it is already selected. 411 (no such group) keeps the session;
	/// any other failure discards it. lostBeforeReply means the join failed on a connection lost before the server
	/// sent any byte of its answer; it is read before the failure discards the connection, after which there is no
	/// buffer to ask.
	struct GroupJoin
	{
		Error error{Error::None};
		bool lostBeforeReply{false};
	};
	Awaitable<GroupJoin> EnsureGroup(std::string_view group);

	/// Drops the session and restarts the pipeline window at its minimum. The window keeps its pipelining pin, if any.
	void Discard() noexcept;

	bool IsOpen() const noexcept { return m_client != nullptr; }
	/// Requires IsOpen().
	NntpClient& Client() noexcept { return *m_client; }
	std::string_view Group() const noexcept { return m_group; }
	ArticleDecoder& Decoder() noexcept { return m_decoder; }
	PipelineWindow& Pipeline() noexcept { return m_pipeline; }

private:
	std::unique_ptr<NntpClient> m_client;
	std::string m_group;
	ArticleDecoder m_decoder;
	PipelineWindow m_pipeline;
};

} // namespace network::nntp

#endif // NETWORK_NNTP_CONNECTION_SLOT_H
