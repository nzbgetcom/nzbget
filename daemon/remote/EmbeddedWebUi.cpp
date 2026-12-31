/*
 *  This file is part of nzbget. See <https://nzbget.com>.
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

#include "EmbeddedWebUi.h"

#include <algorithm>
#include <cstring>

#ifndef DISABLE_GZIP
#include <zlib.h>
#endif

namespace EmbeddedWebUi
{

bool IsAvailable() { return Data::FILE_COUNT > 0; }

const Asset* FindWebFile(std::string_view path)
{
	if (!path.empty() && path.front() == '/')
	{
		path.remove_prefix(1);
	}
	if (path.empty() || Data::FILE_COUNT == 0)
	{
		return nullptr;
	}

	// The generator sorts the table by byte value of the path, the order of std::string_view comparison.
	const Asset* begin = Data::FILES;
	const Asset* end = Data::FILES + Data::FILE_COUNT;
	const Asset* found = std::lower_bound(begin, end, path, [](const Asset& asset, std::string_view key)
										  { return std::string_view(asset.path) < key; });

	return found != end && std::string_view(found->path) == path ? found : nullptr;
}

const Asset* GetConfigTemplate() { return Data::CONFIG_TEMPLATE; }

bool Unpack(const Asset& asset, std::string& out)
{
	if (!asset.gzipped)
	{
		out.assign(reinterpret_cast<const char*>(asset.data), asset.size);
		return true;
	}

#ifdef DISABLE_GZIP
	// The generator stores files uncompressed in builds without zlib, so this is not reached.
	out.clear();
	return false;
#else
	if (asset.originalSize == 0)
	{
		// zlib needs room for output to finish a stream; an empty file has nothing to unpack.
		out.clear();
		return true;
	}

	// The original size is known, so the result is allocated once and inflated in a single pass.
	out.resize(asset.originalSize);

	z_stream stream{};
	// 16 + MAX_WBITS: the data is a gzip stream (with gzip header and trailer), not a raw zlib stream.
	if (inflateInit2(&stream, 16 + MAX_WBITS) != Z_OK)
	{
		out.clear();
		return false;
	}

	stream.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(asset.data));
	stream.avail_in = static_cast<uInt>(asset.size);
	stream.next_out = reinterpret_cast<Bytef*>(out.data());
	stream.avail_out = static_cast<uInt>(out.size());

	const int ret = inflate(&stream, Z_FINISH);
	const bool ok = ret == Z_STREAM_END && stream.total_out == asset.originalSize;
	inflateEnd(&stream);

	if (!ok)
	{
		out.clear();
	}
	return ok;
#endif
}

} // namespace EmbeddedWebUi
