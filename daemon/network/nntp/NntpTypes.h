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

#ifndef NETWORK_NNTP_NNTP_TYPES_H
#define NETWORK_NNTP_NNTP_TYPES_H

#include <cstdint>
#include <vector>

namespace network::nntp
{

/// What the owner lets through. heldFiles are sorted by id; the articles of a held file wait even when forced, except
/// the direct-rename probe of such a file.
struct Admission
{
	bool paused{false};
	bool tempPaused{false};
	std::vector<int64_t> heldFiles;
};

} // namespace network::nntp

#endif // NETWORK_NNTP_NNTP_TYPES_H
