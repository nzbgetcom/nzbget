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

#ifndef NETWORK_ENDPOINT_SELECTOR_H
#define NETWORK_ENDPOINT_SELECTOR_H

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

#include "Dial.h"
#include "Network.h"
#include "WinnerBook.h"

namespace network
{

/**
 * Picks the address of a host:port by measurement instead of resolver order. The first dial of a key races all its
 * endpoints at once, each with its own TCP connect and TLS handshake; the first usable connection wins, and later
 * dials go straight to that winner until its TTL ends or a dial to it fails. Dials that arrive during the probe wait
 * for it and share its failure. Close() wakes the waiters and sends later dials down the staggered race.
 *
 * State changes run on the executor: decisions, waits and forgets are awaited on it, while probe outcomes and Close
 * are posted. The dial itself runs on the caller's executor, which owns the connection. Posting keeps the order:
 * the executor runs posted work before a later decision, so that decision sees it.
 * Ownership: hold it in a std::shared_ptr. Dials in progress and work posted to the executor keep it alive, so the
 * owner may drop it at any time.
 */
class EndpointSelector final : public std::enable_shared_from_this<EndpointSelector>
{
public:
	/// The dial seam. Production dials with Dial; tests substitute a fake.
	using Dialer = std::function<Awaitable<Result<DialedTransport>>(Executor, Endpoints, Options,
		std::shared_ptr<ssl::context>, std::chrono::milliseconds attemptDelay)>;

	explicit EndpointSelector(Executor executor);
	EndpointSelector(Executor executor, Dialer dialer);

	/** Dials host:port (options.host, @p port, options.ipVersion) over @p endpoints, the resolved addresses. */
	Awaitable<Result<DialedTransport>> Connect(Executor executor, uint16_t port, Endpoints endpoints,
		Options options, std::shared_ptr<ssl::context> tls);

	/** After Close(), dials use the staggered race and waiters wake. A dial already past its check is not cancelled. */
	void Close() noexcept;

private:
	using Key = WinnerBook::Key;

	class ProbeGuard;
	struct Decision;
	struct Waiter;

	Awaitable<Decision> DecideOnExecutor(Key key, std::chrono::milliseconds connectTimeout);
	Awaitable<std::optional<Error>> WaitOnExecutor(Key key, std::shared_ptr<Waiter> waiter);
	void EndProbeNow(const Key& key, uint64_t token, std::optional<Error> probeError);
	void RecordNow(const Key& key, tcp::endpoint winner, uint64_t token);
	Awaitable<void> ForgetOnExecutor(Key key, uint64_t generation);
	void WakeWaiters(const Key& key, std::optional<Error> probeError);
	void WakeAllNow();

	Executor m_executor;
	Dialer m_dialer;
	std::atomic<bool> m_closed{false};
	WinnerBook m_winners;
	std::map<Key, std::vector<std::shared_ptr<Waiter>>> m_waiters;
};

}

#endif // NETWORK_ENDPOINT_SELECTOR_H
