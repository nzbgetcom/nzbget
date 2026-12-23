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

#ifndef NETWORK_NNTP_GUARDED_CALL_H
#define NETWORK_NNTP_GUARDED_CALL_H

#include <exception>
#include <new>

#include "Log.h"

namespace network::nntp
{

// A control handler must not take the executor thread down or leave a ticket unreleased; log where it failed.
inline void LogControlFailure(const char* what, const char* detail = nullptr) noexcept
{
	try
	{
		if (detail)
		{
			error("NNTP control handler %s failed: %s", what, detail);
		}
		else
		{
			error("NNTP control handler %s failed", what);
		}
	}
	catch (...)
	{
	}
}

/// Runs fn and logs any exception under the name of the handler; never throws.
template <typename Fn> void RunGuarded(const char* what, Fn&& fn) noexcept
{
	try
	{
		fn();
	}
	catch (const std::bad_alloc&)
	{
		LogControlFailure(what, "out of memory");
	}
	catch (const std::exception& error)
	{
		LogControlFailure(what, error.what());
	}
	catch (...)
	{
		LogControlFailure(what, "unknown exception");
	}
}

}

#endif // NETWORK_NNTP_GUARDED_CALL_H
