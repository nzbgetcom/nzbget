/*
 *  This file is part of nzbget. See <https://nzbget.com>.
 *
 *  Copyright (C) 2004 Sven Henkel <sidddy@users.sourceforge.net>
 *  Copyright (C) 2007-2016 Andrey Prygunkov <hugbug@users.sourceforge.net>
 *  Copyright (C) 2024 Denis <denis@nzbget.com>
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

#include "NntpComponent.h"
#include "AsyncRuntime.h"
#include "Options.h"
#include "ServerPool.h"
#include "Util.h"

NewsServer* ServerPool::GetServerById(int id)
{
	auto serverIt = std::find_if(
		begin(m_servers),
		end(m_servers),
		[&](const std::unique_ptr<NewsServer>& server)
		{
			return server->GetId() == id;
		}
	);

	if (serverIt != end(m_servers))
	{
		return serverIt->get();
	}

	return nullptr;
}


void ServerPool::AddServer(std::unique_ptr<NewsServer> newsServer)
{
	debug("Adding server to ServerPool");

	m_servers.push_back(std::move(newsServer));
	m_sortedServers.push_back(m_servers.back().get());
}

/*
 * Calculate normalized levels for all servers.
 * Normalized Level means: starting from 0 with step 1.
 * The servers of minimum Level must be always used even if they are not active;
 * this is to prevent backup servers to act as main servers.
**/
void ServerPool::NormalizeLevels()
{
	if (m_servers.empty())
	{
		return;
	}

	std::sort(m_sortedServers.begin(), m_sortedServers.end(),
		[](NewsServer* server1, NewsServer* server2)
		{
			return server1->GetLevel() < server2->GetLevel();
		});

	// find minimum level
	int minLevel = m_sortedServers.front()->GetLevel();
	for (NewsServer* newsServer : m_sortedServers)
	{
		if (newsServer->GetLevel() < minLevel)
		{
			minLevel = newsServer->GetLevel();
		}
	}

	m_maxNormLevel = 0;
	int lastLevel = minLevel;
	for (NewsServer* newsServer : m_sortedServers)
	{
		if ((newsServer->GetActive() && !newsServer->GetQuotaReached() && newsServer->GetMaxConnections() > 0) ||
			(newsServer->GetLevel() == minLevel))
		{
			if (newsServer->GetLevel() != lastLevel)
			{
				m_maxNormLevel++;
			}
			newsServer->SetNormLevel(m_maxNormLevel);
			lastLevel = newsServer->GetLevel();
		}
		else
		{
			newsServer->SetNormLevel(-1);
		}
	}
}

void ServerPool::Changed()
{
	debug("Server config has been changed");

	std::vector<network::nntp::ServerConfig> servers;
	{
		Guard guard(m_mutex);

		NormalizeLevels();
		servers = NntpServers(std::chrono::seconds(g_Options->GetArticleTimeout()));
	}
	// Outside the lock: the component takes its own lock and never calls back into the pool.
	// No runtime before start or after stop; a quota change then has no component to update.
	if (AsyncRuntime* app = g_App.load())
	{
		app->GetComponent<network::nntp::NntpComponent>().SetServers(std::move(servers));
	}
}

size_t ServerPool::ActiveConnections() const
{
	return CountActiveConnections(m_servers);
}

size_t ServerPool::ConfiguredConnections() const
{
	size_t total = 0;
	for (const std::unique_ptr<NewsServer>& server : m_servers)
	{
		total += static_cast<size_t>(std::max(server->GetMaxConnections(), 0));
	}
	return total;
}

namespace
{

// The IpVersion option's values: 0 auto, 4 IPv4 only, 6 IPv6 only (see Options).
network::IPVersion IPVersionOf(int option)
{
	switch (option)
	{
		case 4:
			return network::IPVersion::V4;
		case 6:
			return network::IPVersion::V6;
		default:
			return network::IPVersion::Auto;
	}
}

// The Mode option's values: 0 auto, 1 pipelined, 2 sequential (see Options).
network::nntp::PipelineMode PipelineModeOf(int option)
{
	switch (option)
	{
		case 1:
			return network::nntp::PipelineMode::Pipelined;
		case 2:
			return network::nntp::PipelineMode::Sequential;
		default:
			return network::nntp::PipelineMode::Auto;
	}
}

}

// NntpServers casts the certificate level between the two enums, so their values must agree.
static_assert(static_cast<int>(network::CertVerification::None) == Options::cvNone &&
				  static_cast<int>(network::CertVerification::Minimal) == Options::cvMinimal &&
				  static_cast<int>(network::CertVerification::Strict) == Options::cvStrict,
			  "certificate levels of Options and network::CertVerification must match");

std::vector<network::nntp::ServerConfig> ServerPool::NntpServers(std::chrono::seconds articleTimeout) const
{
	std::vector<network::nntp::ServerConfig> servers;
	for (const std::unique_ptr<NewsServer>& server : m_servers)
	{
		network::nntp::ServerConfig serverConfig;
		serverConfig.pipelining = PipelineModeOf(server->GetPipelineMode());
		serverConfig.view.id = server->GetId();
		serverConfig.view.level = server->GetNormLevel();
		serverConfig.view.group = server->GetGroup();
		serverConfig.view.optional = server->GetOptional();
		serverConfig.view.retention = server->GetRetention();
		serverConfig.view.quotaBlocked = server->GetActive() && server->GetMaxConnections() > 0 && server->GetQuotaReached();
		serverConfig.maxConnections = server->GetActive() && !server->GetQuotaReached() ? server->GetMaxConnections() : 0;
		serverConfig.connect = {.name = server->GetName(),
								.host = server->GetHost(),
								.username = server->GetUser(),
								.password = server->GetPassword(),
								.cipher = server->GetCipher(),
								.timeout = articleTimeout,
								.port = server->GetPort(),
								.verification =
									static_cast<network::CertVerification>(server->GetCertVerificationLevel()),
								.joinGroup = server->GetJoinGroup(),
								.tls = server->GetTls(),
								.ipVersion = IPVersionOf(server->GetIpVersion())};
		servers.push_back(std::move(serverConfig));
	}
	return servers;
}

void ServerPool::LogDebugInfo()
{
	info("   ---------- ServerPool");

	info("    Max-Level: %i", m_maxNormLevel);

	Guard guard(m_mutex);

	info("    Servers: %i", (int)m_servers.size());
	for (NewsServer* newsServer : &m_servers)
	{
		info("      %i) %s (%s): Level=%i, NormLevel=%i", newsServer->GetId(), newsServer->GetName(),
			 newsServer->GetHost(), newsServer->GetLevel(), newsServer->GetNormLevel());
	}
}
