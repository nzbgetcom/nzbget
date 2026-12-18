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

#include "PipeliningPolicy.h"

namespace network::nntp
{

void PipeliningPolicy::Reset(std::span<const int> serverIds)
{
	// Built before the members change, so a bad_alloc leaves the policy as it was.
	std::map<int, ServerWire> wires;
	for (const int serverId : serverIds)
	{
		wires.try_emplace(serverId);
	}
	m_wire = std::move(wires);
	m_rejected.clear();
	m_refusedOnce.clear();
}

bool PipeliningPolicy::IsRejected(int serverId) const
{
	return m_rejected.contains(serverId);
}

bool PipeliningPolicy::Refuse(int serverId)
{
	if (m_rejected.contains(serverId) || m_refusedOnce.insert(serverId).second)
	{
		return false;
	}
	// The insert may throw; until it succeeds the count stays, so the next refusal still pins.
	m_rejected.insert(serverId);
	m_refusedOnce.erase(serverId);
	return true;
}

void PipeliningPolicy::Accept(int serverId)
{
	m_refusedOnce.erase(serverId);
}

void PipeliningPolicy::RecordWire(int serverId, int64_t nowSec, const WireSample& sample)
{
	const auto wire = m_wire.find(serverId);
	if (wire == m_wire.end())
	{
		return;
	}
	if (sample.hasLatency)
	{
		wire->second.timing.RecordLatency(nowSec, sample.latency);
	}
	if (sample.hasGap)
	{
		wire->second.timing.RecordGap(nowSec, sample.gap);
		wire->second.probe = ServerWire::FLOOR;
	}
	if (sample.idle)
	{
		wire->second.probe = std::min(wire->second.probe + 1, MAX_PIPELINE_DEPTH);
	}
}

std::optional<size_t> PipeliningPolicy::Depth(int serverId, int64_t nowSec, size_t connections, size_t queued) const
{
	const auto wire = m_wire.find(serverId);
	if (wire == m_wire.end())
	{
		return std::nullopt;
	}
	const ServerWire& server = wire->second;
	const double gap = server.timing.MeanGap(nowSec);
	const size_t target = gap > 0 ? PipelineDepthFromWire(server.timing.MinLatency(nowSec), gap) : server.probe;
	return TailPipelineDepth(target, queued, connections);
}

} // namespace network::nntp
