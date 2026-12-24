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

#ifndef NETWORK_NNTP_ARTICLE_OUTPUT_H
#define NETWORK_NNTP_ARTICLE_OUTPUT_H

#include <cstdint>
#include <span>

#include "DecodeTypes.h"

namespace network::nntp
{

enum class StartResult
{
	Started,
	Duplicate,
	Failed
};

/// Destination of one accepted article. Every call runs on a disk lane, synchronously, and only
/// for the article's own range, so an implementation may block.
class ArticleOutput
{
public:
	virtual ~ArticleOutput() = default;

	/// Opens the target for this article. Failed cleans up by itself; Duplicate is not an error.
	virtual StartResult Start(const ArticleMeta& meta, int64_t expectedLength) = 0;
	/// Decoded bytes in order, after Started. The span is valid for the duration of the call only.
	virtual bool Write(std::span<const char> data) = 0;
	/// Closes the target after Started. success=false discards a partial article. crc is the article's CRC as
	/// the file will be verified (0 when unknown); it is recorded only for a successful article.
	/// Returns true only when success was requested and the article is in place; false means it is not written.
	virtual bool Finish(bool success, uint32_t crc) = 0;
};

} // namespace network::nntp

#endif // NETWORK_NNTP_ARTICLE_OUTPUT_H
