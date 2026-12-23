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

#include "ArticleExpectation.h"

namespace network::nntp
{

bool MatchesExpectation(const ArticleMeta& meta, const ArticleExpectation& expect) noexcept
{
	// A raw article has no =ybegin header to check; its size is bounded by the sink instead.
	if (meta.format == ArticleFormat::Raw)
	{
		return true;
	}
	if (meta.offset < 0 || meta.size < 0 || meta.size > MAX_ARTICLE_BYTES)
	{
		return false;
	}
	// The header's decoded size of this article cannot exceed what the NZB records for it. A larger declaration
	// is another post's article under the same Message-ID, and must not reach the sink.
	if (meta.format == ArticleFormat::Yenc && expect.encodedBytes > 0 &&
		meta.size > expect.encodedBytes + NZB_SIZE_ALLOWANCE)
	{
		return false;
	}

	if (expect.maxFileSize > 0 && meta.fileSize > expect.maxFileSize)
	{
		return false;
	}
	// Only a single-part header declares the whole file; on a multipart article =ybegin size= may be the part size.
	const int64_t fileSize = meta.multipart ? 0 : meta.fileSize;
	const int64_t bound = fileSize > 0 ? fileSize : expect.maxFileSize;
	if (bound > 0 && (meta.offset > bound || meta.size > bound - meta.offset))
	{
		return false;
	}
	// The article fits the bound (checked above), so an overlap needs its start inside the file.
	if (bound > 0 && meta.offset < bound && expect.written &&
		expect.written->Overlaps(meta.offset, meta.offset + meta.size))
	{
		return false;
	}
	return true;
}

} // namespace network::nntp
