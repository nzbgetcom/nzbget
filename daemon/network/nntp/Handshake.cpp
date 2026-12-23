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

#include "Handshake.h"

namespace network::nntp
{

namespace
{

/// Servers occasionally repeat a credential prompt; stop instead of looping forever.
constexpr int MAX_RETRIES = 10;

bool IsSuccess(int code) noexcept { return code >= 200 && code <= 299; }

} // namespace

Handshake::Handshake(std::string_view username, std::string_view password) noexcept
	: m_username(username), m_password(password)
{
}

Handshake::Step Handshake::OnReply(const StatusLine& status) noexcept
{
	switch (m_state)
	{
		case State::Greeting:
			if (!IsSuccess(status.code))
			{
				return Failed(Classify(status));
			}
			if (m_username.empty())
			{
				m_state = State::Done;
				return Done();
			}
			m_state = State::AuthUser;
			return Send("AUTHINFO USER ", m_username);
		case State::AuthUser:
			if (status.code == 281)
			{
				m_state = State::Done;
				return Done();
			}
			if (status.code == 381)
			{
				m_state = State::AuthPass;
				return Send("AUTHINFO PASS ", m_password);
			}
			// 480 here means the server wants the user name again, for example after a timeout.
			if (status.code == 480 && ++m_retries <= MAX_RETRIES)
			{
				return Send("AUTHINFO USER ", m_username);
			}
			return Failed(Classify(status));
		case State::AuthPass:
			if (IsSuccess(status.code))
			{
				m_state = State::Done;
				return Done();
			}
			if (status.code == 381 && ++m_retries <= MAX_RETRIES)
			{
				return Send("AUTHINFO PASS ", m_password);
			}
			return Failed(Classify(status));
		case State::Done:
		case State::Failed:
			break;
	}
	return Failed(Classify(status));
}

Handshake::Step Handshake::Send(std::string_view command, std::string_view argument) noexcept
{
	return Step{Type::Send, command, argument, Reply{}};
}

Handshake::Step Handshake::Done() noexcept { return Step{Type::Done, {}, {}, Reply{}}; }

Handshake::Step Handshake::Failed(Reply reply) noexcept
{
	m_state = State::Failed;
	// A non-success reply may carry no error (1xx, an unexpected 2xx, a repeated 3xx).
	// Leaving it None would make the failed session look healthy to the caller.
	if (reply.error == Error::None)
	{
		reply.error = Error::NntpUnexpectedResponse;
	}
	return Step{Type::Failed, {}, {}, reply};
}

} // namespace network::nntp
