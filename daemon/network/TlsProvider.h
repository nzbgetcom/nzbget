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

#ifndef NETWORK_TLS_PROVIDER_H
#define NETWORK_TLS_PROVIDER_H

#include <memory>
#include <string>

#include "Error.h"
#include "Network.h"

namespace network
{

/** Mirrors Options::ECertVerifLevel (daemon/main/Options.h) without depending on it. */
enum class CertVerification
{
	None,	 // no verification at all
	Minimal, // verify the chain; same context as Strict, the hostname check is the connection's (verifyHostname)
	Strict	 // same context as Minimal; a caller that needs the hostname checked must also set verifyHostname
};

/** Client TLS contexts for a verification level and cipher; Get may be awaited from any executor and returns Canceled once the implementation is closed. */
class TlsProvider
{
public:
	virtual ~TlsProvider() = default;
	virtual Awaitable<Result<std::shared_ptr<ssl::context>>> Get(CertVerification verification, std::string cipher = {}) = 0;
};

} // namespace network

#endif // NETWORK_TLS_PROVIDER_H
