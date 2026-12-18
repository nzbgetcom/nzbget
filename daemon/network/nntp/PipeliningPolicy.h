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

#ifndef NETWORK_NNTP_PIPELINING_POLICY_H
#define NETWORK_NNTP_PIPELINING_POLICY_H

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <span>

#include "PipelineWindow.h"
#include "ServerWireTiming.h"

namespace network::nntp
{

/// Which servers refuse pipelining, and the measured wire timing of each server. It has no lock of its own: every call is
/// made under the component's mutex. It works on server ids only, so it does not depend on the server configuration.
class PipeliningPolicy final
{
public:
	/// Forgets every refusal and starts a new load measurement for each listed server.
	void Reset(std::span<const int> serverIds);
	bool IsRejected(int serverId) const;
	/// Counts one refused fetch. True when it pins the server: the second refusal with no accepted fetch in between.
	bool Refuse(int serverId);
	/// A fetch of the server got articles: the next refusal starts again from one.
	void Accept(int serverId);
	/// Records the wire timing of one completed body of the server.
	void RecordWire(int serverId, int64_t nowSec, const WireSample& sample);
	/// Depth of one connection, bounded by the `queued` articles this server may serve. With busy-wire samples in the
	/// window it is PipelineDepthFromWire; without them it is the server's probe, which rises on every idle wait.
	std::optional<size_t> Depth(int serverId, int64_t nowSec, size_t connections, size_t queued) const;

private:
	std::set<int> m_rejected;
	std::set<int> m_refusedOnce; // servers with one refusal and no accepted fetch since
	// Lookups never insert, so recording a result cannot allocate.
	struct ServerWire
	{
		ServerWireTiming timing;
		static constexpr size_t FLOOR = DEFAULT_PIPELINE_DEPTH; // LimitsFor minimum
		size_t probe{FLOOR}; // grows on idle waits, up to MAX_PIPELINE_DEPTH; a busy gap resets it to FLOOR
	};
	std::map<int, ServerWire> m_wire;
};

} // namespace network::nntp

#endif // NETWORK_NNTP_PIPELINING_POLICY_H
