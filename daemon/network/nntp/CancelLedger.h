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

#ifndef NETWORK_NNTP_CANCEL_LEDGER_H
#define NETWORK_NNTP_CANCEL_LEDGER_H

#include <cstdint>
#include <map>
#include <span>
#include <vector>

namespace network::nntp
{

/// Which jobs a cancel of their file covers: those submitted before the cancel, not the later ones.
/// Guarded by the owner's mutex.
class CancelLedger
{
public:
	/// The submit position of a new job.
	uint64_t NextPosition() noexcept { return ++m_submitCount; }

	bool Covers(int64_t fileId, uint64_t position) const
	{
		if (m_cancelledThrough.empty())
		{
			return false;
		}
		const auto cancelled = m_cancelledThrough.find(fileId);
		return cancelled != m_cancelledThrough.end() && position <= cancelled->second;
	}

	/// Records a cancel of the files: all of them, or none when it throws bad_alloc.
	void Record(std::span<const int64_t> fileIds)
	{
		std::vector<int64_t> inserted;
		inserted.reserve(fileIds.size());
		try
		{
			for (const int64_t fileId : fileIds)
			{
				if (m_cancelledThrough.try_emplace(fileId, uint64_t{0}).second)
				{
					inserted.push_back(fileId);
				}
			}
		}
		catch (...)
		{
			for (const int64_t fileId : inserted)
			{
				m_cancelledThrough.erase(fileId);
			}
			throw;
		}
		// Every key exists, so assigning the values cannot throw.
		for (const int64_t fileId : fileIds)
		{
			m_cancelledThrough.find(fileId)->second = m_submitCount;
		}
	}

	void Forget(int64_t fileId) { m_cancelledThrough.erase(fileId); }

private:
	std::map<int64_t, uint64_t> m_cancelledThrough; // file id -> submit position of its last cancel
	uint64_t m_submitCount{0};
};

} // namespace network::nntp

#endif // NETWORK_NNTP_CANCEL_LEDGER_H
