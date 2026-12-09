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
#ifndef PERFORMANCE_VALIDATOR_H
#define PERFORMANCE_VALIDATOR_H

#include "NewsServer.h"
#include "Options.h"
#include "SectionValidator.h"

namespace SystemHealth::Performance
{
class PerformanceValidator final : public SectionValidator
{
public:
	PerformanceValidator(const Options& options, const Servers& servers);
	std::string_view GetName() const override { return "Performance"; }
};

class NetworkThreadsValidator : public Validator
{
public:
	NetworkThreadsValidator(const Options& options, const Servers& servers) : m_options(options), m_servers(servers) {}
	std::string_view GetName() const override { return Options::NETWORKTHREADS; }
	Status Validate() const override;

private:
	const Options& m_options;
	const Servers& m_servers;
};

class DiskThreadsValidator : public Validator
{
public:
	DiskThreadsValidator(const Options& options, const Servers& servers) : m_options(options), m_servers(servers) {}
	std::string_view GetName() const override { return Options::DISKTHREADS; }
	Status Validate() const override;

private:
	const Options& m_options;
	const Servers& m_servers;
};

} // namespace SystemHealth::Performance

#endif // PERFORMANCE_VALIDATOR_H
