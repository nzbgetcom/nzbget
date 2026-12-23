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

#ifndef NETWORK_NNTP_LEASE_REGISTRY_H
#define NETWORK_NNTP_LEASE_REGISTRY_H

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <vector>

#include <algorithm>

#include "Async.h"
#include "Network.h"

namespace network::nntp
{

// Check: a server check, holds no connection of the dispatcher. Dial: opens a connection and has no article yet.
// Article: serves the articles of the group its first claim took.
enum class LeaseKind
{
	Check,
	Dial,
	Article
};

struct Running
{
	std::shared_ptr<asio::cancellation_signal> signal;
	async::Executor executor; // the task's coroutine runs here; the signal must be emitted on it
	LeaseKind kind;
	// Files of the claimed articles this lease still holds; one id per unsettled article. CancelFile matches any of
	// them; a lease without articles has none.
	std::vector<int64_t> fileIds;
	bool finishing{false}; // the lease has returned its connection; it no longer counts as a dial without an article
	int serverId{0};	  // configured server the lease was acquired for

	bool HasFile(int64_t fileId) const noexcept
	{
		return std::ranges::find(fileIds, fileId) != fileIds.end();
	}
	void TrackFile(int64_t fileId) { fileIds.push_back(fileId); }
	void UntrackFile(int64_t fileId) noexcept
	{
		const auto found = std::ranges::find(fileIds, fileId);
		if (found != fileIds.end())
		{
			fileIds.erase(found);
		}
	}
};

/// The running leases and checks, keyed by their cancellation signal. Guarded by the owner's mutex: every member
/// function is called with it held, and WaitEmpty releases it while waiting.
class LeaseRegistry
{
public:
	using Key = asio::cancellation_signal*;

	// The signal is emitted on the lease's executor: its handler touches the coroutine frame owned there.
	struct CancelTarget
	{
		std::shared_ptr<asio::cancellation_signal> signal;
		async::Executor executor;
		int serverId{0};
	};

	void Add(Key key, Running running);
	Running* Find(Key key);
	void Erase(Key key);
	const std::map<Key, Running>& Entries() const noexcept { return m_running; }
	bool Empty() const noexcept { return m_running.empty(); }

	/// Erases key when the frame ends, then wakes WaitEmpty. The owner's mutex is held only for the erase.
	class Scoped
	{
	public:
		Scoped(std::mutex& mutex, LeaseRegistry& registry, Key key) noexcept
			: m_mutex(mutex), m_registry(registry), m_key(key)
		{
		}
		~Scoped()
		{
			{
				std::lock_guard<std::mutex> lock(m_mutex);
				m_registry.Erase(m_key);
			}
			m_registry.NotifyDone();
		}
		Scoped(const Scoped&) = delete;
		Scoped& operator=(const Scoped&) = delete;

	private:
		std::mutex& m_mutex;
		LeaseRegistry& m_registry;
		Key m_key;
	};

	/// Emits the cancellation of every lease of a listed file, in one pass; fileIds must be sorted. A lease ends through
	/// its own completion, which reports Canceled.
	/// @return The targets to cancel; built before taking ownership of any state a throw must not lose.
	std::vector<CancelTarget> TargetsForFiles(std::span<const int64_t> fileIds) const;
	/// The targets of running leases of any listed server.
	std::vector<CancelTarget> TargetsForServers(std::span<const int> serverIds) const;
	/// Posts the cancellation of each target; a target that cannot be posted is left to finish on its own.
	static void Deliver(std::span<const CancelTarget> targets) noexcept;
	/// Posts the cancellation of every lease.
	void CancelAll() noexcept;
	void WaitEmpty(std::unique_lock<std::mutex>& lock);
	/// Wakes WaitEmpty; called after an Erase, once the owner's mutex is released.
	void NotifyDone() noexcept;

private:
	std::map<Key, Running> m_running;
	std::condition_variable m_done;
};

} // namespace network::nntp

#endif // NETWORK_NNTP_LEASE_REGISTRY_H
