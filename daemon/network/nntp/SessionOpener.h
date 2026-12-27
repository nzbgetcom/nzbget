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

#ifndef NETWORK_NNTP_SESSION_OPENER_H
#define NETWORK_NNTP_SESSION_OPENER_H

#include <algorithm>
#include <chrono>
#include <memory>
#include <string>
#include <string_view>

#include "EndpointCache.h"
#include "Network.h"
#include "TlsContexts.h"
#include "NntpClient.h"
#include "Reply.h"

namespace network
{
class EndpointSelector;
}

namespace network::nntp
{

/// Upper bound of one step of setting up a connection; see DialBudget.
inline constexpr std::chrono::milliseconds DIAL_CEILING{20000};

/// Parameters of a one-off server check (the testserver RPC) and of a configured server's connections.
struct ServerCheck
{
	std::string name; // display name for log messages only
	std::string host;
	std::string username;
	std::string password;
	std::string cipher;
	std::chrono::seconds timeout{60};
	// Budget for each step of setting up a connection (see DialBudget). Reads after the session is open use timeout.
	std::chrono::milliseconds dialTimeout{DIAL_CEILING};
	int port{119};
	CertVerification verification{CertVerification::Strict};
	bool joinGroup{false}; // select one of an article's groups before asking for it
	bool tls{false};
	IPVersion ipVersion{IPVersion::Auto};
};

/// The budget for each step of setting up a connection: connecting, and separately greeting and authenticating.
/// Reads after the session is open keep the server timeout. A zero server timeout means no read limit, so the dial
/// keeps its own budget.
inline std::chrono::milliseconds DialBudget(const ServerCheck& server) noexcept
{
	if (server.timeout.count() <= 0)
	{
		return server.dialTimeout;
	}
	return std::min<std::chrono::milliseconds>(server.timeout, server.dialTimeout);
}

/// Supplies a connected transport. Implementations own DNS, dialing and TLS.
class Connector
{
public:
	virtual ~Connector() = default;

	/// Called once per attempt.
	virtual Awaitable<Result<std::shared_ptr<Transport>>> Connect() = 0;
};

/// Builds the connector for one server.
class ConnectorFactory
{
public:
	virtual ~ConnectorFactory() = default;

	/// @param executor the executor the connector's connections run on.
	virtual Result<std::unique_ptr<Connector>> Make(const ServerCheck& server, Executor executor) = 0;
};

/// Dials the server over TCP, with TLS when the server asks for it.
class DialConnectorFactory final : public ConnectorFactory
{
public:
	/// @param dns caches the server's endpoints across sessions; null resolves every dial.
	/// @param selector picks the winning address per server; null dials with the staggered race alone.
	explicit DialConnectorFactory(std::shared_ptr<TlsProvider> tls, std::shared_ptr<EndpointCache> dns = nullptr,
								  std::shared_ptr<EndpointSelector> selector = nullptr) noexcept
		: m_tls(std::move(tls)), m_dns(std::move(dns)), m_selector(std::move(selector))
	{
	}

	Result<std::unique_ptr<Connector>> Make(const ServerCheck& server, Executor executor) override;

private:
	std::shared_ptr<TlsProvider> m_tls;
	std::shared_ptr<EndpointCache> m_dns;
	std::shared_ptr<EndpointSelector> m_selector;
};

/// Resolves the configured host and dials it. A null @p tls dials plain TCP; otherwise each Connect asks it for a context.
class DialConnector final : public Connector
{
public:
	DialConnector(Executor executor, Options options, int port, std::shared_ptr<TlsProvider> tls,
				  CertVerification verification, std::string cipher, std::shared_ptr<EndpointCache> dns,
				  std::shared_ptr<EndpointSelector> selector);

	Awaitable<Result<std::shared_ptr<Transport>>> Connect() override;

private:
	Executor m_executor;
	Options m_options;
	std::shared_ptr<TlsProvider> m_tls;
	std::shared_ptr<EndpointCache> m_dns;
	std::shared_ptr<EndpointSelector> m_selector;
	std::string m_cipher;
	int m_port;
	CertVerification m_verification;
};

/// Where a session attempt ended. On success @c error stays None.
struct SessionOutcome
{
	Phase phase{Phase::Connect};
	Error error{Error::None};
	int code{0};
	std::string text;

	bool Ok() const noexcept { return error == Error::None; }
	/// User-facing text; @p name and @p host describe the server being checked.
	std::string Describe(std::string_view name, std::string_view host) const;
};

struct OpenedSession
{
	std::unique_ptr<NntpClient> client;
	SessionOutcome outcome;

	bool Ok() const noexcept { return client != nullptr; }
};

/// Dials, reads the greeting, and runs the authentication sequence. On failure no
/// session is returned and nothing stays open.
/// budget bounds the greeting and authentication; connecting is bounded by the connector's own connect timeout.
/// onReceived is set before the greeting is read, so it reports every byte the session reads.
Awaitable<OpenedSession> OpenSession(Connector& connector, std::string_view username, std::string_view password,
									 std::chrono::milliseconds budget, const std::function<void(size_t)>& onReceived);

} // namespace network::nntp

#endif // NETWORK_NNTP_SESSION_OPENER_H
