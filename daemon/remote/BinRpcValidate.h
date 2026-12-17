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


#ifndef BINRPCVALIDATE_H
#define BINRPCVALIDATE_H

#include <algorithm>
#include <cstdint>
#include <cstring>

// Checks on lengths and strings read from the legacy binary RPC wire.
// Pure functions without I/O, so they are unit-tested without a socket.
namespace binrpcvalidate
{
constexpr int64_t MAX_NZB_LEN = 64LL * 1024 * 1024;
constexpr int64_t MAX_LOG_TEXT_LEN = 1024 * 1024;
constexpr int64_t MAX_EDIT_QUEUE_LEN = 1024 * 1024;

inline bool ValidTrailingLen(int64_t len, int64_t maxLen)
{
	return len >= 1 && len <= maxLen;
}

// Wire layout of an edit request: [text][int32 ids...][names...]. The sum must equal the trailing length exactly.
inline bool ValidEditQueueLayout(int64_t nrIds, int64_t nrNames, int64_t namesLen, int64_t textLen, int64_t bufLen)
{
	if (nrIds < 0 || nrNames < 0 || namesLen < 0 || textLen < 0)
	{
		return false;
	}
	return bufLen <= MAX_EDIT_QUEUE_LEN &&
		textLen + nrIds * static_cast<int64_t>(sizeof(int32_t)) + namesLen == bufLen;
}

// The k-th name ends at the k-th NUL of the region, so nrNames names terminate inside it iff it holds nrNames NULs.
inline bool NamesTerminated(const char* names, int64_t namesLen, int64_t nrNames)
{
	return std::count(names, names + namesLen, '\0') >= nrNames;
}

inline bool TextTerminated(const char* text, int64_t textLen)
{
	return textLen == 0 || memchr(text, '\0', static_cast<size_t>(textLen)) != nullptr;
}
}

#endif
