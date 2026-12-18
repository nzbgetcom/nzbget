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
 * State changes run on the strand; the dial itself runs on the caller's executor, which owns the connection. Work
 * for the strand is posted, not awaited: the strand runs it in order, so a later decision always sees it.
 * Ownership: the strand's executor and any dial in progress must not outlive the selector. The owner calls Close(),
 * then stops the executor and drains it, before the selector is destroyed.
 */
class EndpointSelector final
{
public:
	/// What a dial returns: the connection and the endpoint it reached, which the selector remembers.
	struct Dialed
	{
		std::shared_ptr<Connection> connection;
		tcp::endpoint endpoint;
	};

	/// The dial seam. Production dials with Dial; tests substitute a fake.
	using Dialer = std::function<Awaitable<Result<Dialed>>(Executor, Endpoints, Options,
		std::shared_ptr<ssl::context>, std::chrono::milliseconds attemptDelay)>;

	explicit EndpointSelector(Strand strand);
	EndpointSelector(Strand strand, Dialer dialer);

	/** Dials host:port (options.host, @p port, options.ipVersion) over @p endpoints, the resolved addresses. */
	Awaitable<Result<std::shared_ptr<Connection>>> Connect(Executor executor, uint16_t port, Endpoints endpoints,
		Options options, std::shared_ptr<ssl::context> tls);

	/** After Close(), dials use the staggered race and waiters wake. A dial already past its check is not cancelled. */
	void Close() noexcept;

private:
	using Key = WinnerBook::Key;

	class ProbeGuard;
	struct Decision;
	struct Waiter;

	Awaitable<Decision> DecideOnStrand(Key key);
	Awaitable<std::optional<Error>> WaitOnStrand(Key key, std::shared_ptr<Waiter> waiter);
	void EndProbeNow(const Key& key, std::optional<Error> probeError);
	void RecordNow(const Key& key, tcp::endpoint winner);
	void ForgetNow(const Key& key, uint64_t generation);
	void WakeWaiters(const Key& key, std::optional<Error> probeError);
	void WakeAllNow();

	Strand m_strand;
	Dialer m_dialer;
	std::atomic<bool> m_closed{false};
	WinnerBook m_winners;
	std::map<Key, std::vector<std::shared_ptr<Waiter>>> m_waiters;
};

}

#endif // NETWORK_ENDPOINT_SELECTOR_H
