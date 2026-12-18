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

#ifndef NETWORK_NNTP_HANDSHAKE_H
#define NETWORK_NNTP_HANDSHAKE_H

#include <string_view>

#include "Reply.h"
#include "StatusLine.h"

namespace network::nntp
{

/// Server-driven authentication sequence without I/O: feed it the greeting and then
/// each reply, and it returns the next command or the final state. The greeting alone
/// selects reader mode, so MODE READER is never sent.
class Handshake
{
public:
	enum class Type
	{
		Send,
		Done,
		Failed
	};

	struct Step
	{
		Type type{Type::Failed};
		std::string_view command;  ///< Send: verb with its trailing space
		std::string_view argument; ///< Send: argument; empty when the command takes none
		Reply reply;			   ///< Failed: the reply that stopped the handshake
	};

	/// The credentials must outlive the handshake.
	Handshake(std::string_view username, std::string_view password) noexcept;

	/// Consumes one server reply and returns the next step. Pure and no-throw.
	Step OnReply(const StatusLine& status) noexcept;

private:
	enum class State
	{
		Greeting,
		AuthUser,
		AuthPass,
		Done,
		Failed
	};

	Step Send(std::string_view command, std::string_view argument) noexcept;
	Step Done() noexcept;
	Step Failed(Reply reply) noexcept;

	std::string_view m_username;
	std::string_view m_password;
	State m_state{State::Greeting};
	int m_retries{0};
};

} // namespace network::nntp

#endif // NETWORK_NNTP_HANDSHAKE_H
