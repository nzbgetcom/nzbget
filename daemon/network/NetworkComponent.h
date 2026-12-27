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

#ifndef NETWORK_COMPONENT_H
#define NETWORK_COMPONENT_H

#include <memory>

#include "Component.h"
#include "DnsCache.h"
#include "EndpointSelector.h"
#include "Types.h"
#include "TlsContexts.h"
#include "http/HttpClient.h"

namespace network
{

/// Owns the HTTP client with its TLS contexts and DNS cache.
class NetworkComponent final : public async::Component
{
public:
	struct Config
	{
		fs::path certStore;
		bool certCheck{true};
		http::HttpOptions http{};
	};

	NetworkComponent(Config config, async::Executor executor, http::Dialer dialer = {});

	std::shared_ptr<http::HttpClient> GetHttpClient() const noexcept { return m_httpClient; }
	/// Holders must drop these before the network pool is destroyed: each cache's executor dies with that pool's io_context.
	std::shared_ptr<TlsContexts> GetTlsContexts() const noexcept { return m_tlsContexts; }
	std::shared_ptr<DnsCache> GetDnsCache() const noexcept { return m_dnsCache; }
	std::shared_ptr<EndpointSelector> GetEndpointSelector() const noexcept { return m_endpointSelector; }

	/// Trust store from Config, shared with the blocking TLS stack; null when certificate checking is off.
	std::shared_ptr<X509_STORE> GetCertStore() const noexcept { return m_tlsContexts->GetCertStore(); }

	/// Closes the TLS, DNS and endpoint caches, cancels in-flight HTTP requests and waits for them to finish; there is no deadline, the second stop signal is the escape.
	/// Must run before the network pool stops: callers that passed the closed check still need its executors.
	void Stop() noexcept override;

private:
	std::shared_ptr<TlsContexts> m_tlsContexts;
	std::shared_ptr<DnsCache> m_dnsCache;
	std::shared_ptr<EndpointSelector> m_endpointSelector;
	std::shared_ptr<http::HttpClient> m_httpClient;
};

}

namespace async
{
template<> struct ComponentTraits<network::NetworkComponent>
{
	static constexpr ComponentId Id = ComponentId::Network;
	static constexpr std::string_view Name = "network";
};
}

#endif // NETWORK_COMPONENT_H
