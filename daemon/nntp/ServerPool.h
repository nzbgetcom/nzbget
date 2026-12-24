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


#ifndef SERVERPOOL_H
#define SERVERPOOL_H

#include "Log.h"
#include "Container.h"
#include "Thread.h"
#include "NewsServer.h"

#include <chrono>
#include <vector>

namespace network::nntp
{
struct ServerConfig;
}

/// Configured news servers and their normalized levels. Connections are owned by the NNTP component.
class ServerPool : public Debuggable
{
public:
	typedef std::vector<NewsServer*> RawServerList;

	void AddServer(std::unique_ptr<NewsServer> newsServer);
	void NormalizeLevels();
	Servers* GetServers() { return &m_servers; } // Only for read access (no lockings)
	NewsServer* GetServerById(int id);
	void Changed();
	/// Server settings as the NNTP component takes them; inactive servers get maxConnections 0.
	std::vector<network::nntp::ServerConfig> NntpServers(std::chrono::seconds articleTimeout) const;
	/// Sum of maximum connections over active servers. The caller holds m_mutex, or calls before the pools start.
	size_t ActiveConnections() const;
	/// Sum of maximum connections over all servers, active or not.
	size_t ConfiguredConnections() const;

protected:
	virtual void LogDebugInfo();

private:
	Servers m_servers;
	RawServerList m_sortedServers;
	int m_maxNormLevel = 0;
	Mutex m_mutex;
};

extern ServerPool* g_ServerPool;

#endif
