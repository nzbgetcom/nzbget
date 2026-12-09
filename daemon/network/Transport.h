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

#ifndef NETWORK_TRANSPORT_H
#define NETWORK_TRANSPORT_H

#include "Network.h"

namespace network
{

/**
 * Byte stream of one connected session. Read and Send run on its executor; only Cancel() is thread-safe.
 */
class Transport
{
public:
	virtual ~Transport() = default;

	/// Reads at most buffer.size() bytes. The peer closing the stream is an error (ConnectionLost), not a zero count.
	virtual Awaitable<Result<size_t>> Read(MutableBuffer buffer) = 0;
	virtual Awaitable<Result<void>> Send(ConstBuffer buffer) = 0;
	/// Closes the stream from any thread; operations in flight fail.
	virtual void Cancel() noexcept = 0;
};

} // namespace network

#endif // NETWORK_TRANSPORT_H
