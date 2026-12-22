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

#include "StreamConnector.h"

#include <utility>

#include "TcpTransport.h"

using namespace network;

Awaitable<Result<std::shared_ptr<Transport>>> DirectStreamConnector::Connect(Executor executor, tcp::endpoint endpoint,
	Options options)
{
	auto transport = std::make_shared<TcpTransport>(executor, std::move(options));
	auto connected = co_await transport->Connect(endpoint);
	if (connected.has_error())
	{
		co_return connected.error();
	}
	co_return std::shared_ptr<Transport>(std::move(transport));
}
