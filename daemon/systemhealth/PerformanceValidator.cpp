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

#include <algorithm>
#include <thread>

#include "PerformanceValidator.h"
#include "ThreadPlan.h"
#include "Validators.h"

namespace SystemHealth::Performance
{

namespace
{
size_t ToSize(int value)
{
	return static_cast<size_t>(std::max(value, 0));
}

// minimumUsed: threads the pool uses even without connections (the network pool's HTTP share), so they are not idle.
Status CheckThreadCount(std::string_view optionName, size_t threads, size_t automatic, size_t connections,
						size_t minimumUsed, size_t cores)
{
	const std::string name = "'" + std::string(optionName) + "'";
	if (threads == 0)
	{
		return Status::Info(name + " is automatic: " + std::to_string(automatic) + " thread(s) on this machine");
	}
	if (connections > 0 && threads > std::max(connections, minimumUsed))
	{
		return Status::Warning(name + " (" + std::to_string(threads) + ") is more than the " +
							   std::to_string(connections) + " server connections. Extra threads would stay idle");
	}
	if (cores > 0 && threads > 2 * cores)
	{
		return Status::Warning(name + " (" + std::to_string(threads) +
							   ") is more than twice the number of CPU cores (" + std::to_string(cores) +
							   "). Extra threads may add context switching without more throughput");
	}
	return Status::Info(name + " is set to " + std::to_string(threads) + "; automatic would be " +
						std::to_string(automatic));
}
} // namespace

PerformanceValidator::PerformanceValidator(const Options& options, const Servers& servers)
{
	m_validators.reserve(2);
	m_validators.push_back(std::make_unique<NetworkThreadsValidator>(options, servers));
	m_validators.push_back(std::make_unique<DiskThreadsValidator>(options, servers));
}

Status NetworkThreadsValidator::Validate() const
{
	const size_t cores = std::thread::hardware_concurrency();
	const size_t connections = CountActiveConnections(m_servers);
	const size_t disk = ToSize(m_options.GetDiskThreads());
	const size_t automatic = async::MakeThreadPlan(cores, connections, 0, disk).network;
	return CheckThreadCount(Options::NETWORKTHREADS, ToSize(m_options.GetNetworkThreads()), automatic, connections,
							async::MIN_NETWORK_THREADS, cores);
}

Status DiskThreadsValidator::Validate() const
{
	const size_t cores = std::thread::hardware_concurrency();
	const size_t connections = CountActiveConnections(m_servers);
	const size_t network = ToSize(m_options.GetNetworkThreads());
	const size_t automatic = async::MakeThreadPlan(cores, connections, network, 0).disk;
	return CheckThreadCount(Options::DISKTHREADS, ToSize(m_options.GetDiskThreads()), automatic, connections, 0, cores);
}

} // namespace SystemHealth::Performance
