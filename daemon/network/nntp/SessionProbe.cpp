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

#include "ArticleDeadline.h"
#include "SessionProbe.h"

namespace network::nntp
{

namespace
{

// RFC 3977 §7.1.2: DATE answers 111, and any command resets the server's autologout (§3.1). Any reply proves the
// session alive except a 400, which ends it (§3.2.1).
constexpr std::chrono::seconds LIVENESS_TIMEOUT{8};
constexpr int SERVICE_DISCONTINUED = 400;

} // namespace

Awaitable<bool> SessionAlive(NntpClient& client)
{
	ArticleDeadline deadline([&client](auto cap) { client.SetReadCap(cap); });
	deadline.Start(LIVENESS_TIMEOUT);
	auto reply = co_await client.Command("DATE", "");
	deadline.Stop();
	co_return reply.has_value() && reply.value().code != SERVICE_DISCONTINUED;
}

Awaitable<void> QuitIdleSession(std::unique_ptr<ConnectionSlot> connection)
{
	if (!connection->IsOpen())
	{
		co_return;
	}
	NntpClient& client = connection->Client();
	ArticleDeadline deadline([&client](auto cap) { client.SetReadCap(cap); });
	deadline.Start(QUIT_TIMEOUT);
	co_await client.Quit();
	deadline.Stop();
}

} // namespace network::nntp
