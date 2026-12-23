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

#ifndef NETWORK_NNTP_ARTICLE_EXPECTATION_H
#define NETWORK_NNTP_ARTICLE_EXPECTATION_H

#include <cstdint>

#include "DecodeTypes.h"
#include "WrittenRanges.h"

namespace network::nntp
{

/// Slack above the NZB bytes attribute for a yEnc article's header lines and any framing a poster or indexer
/// counts differently. A decoded article is smaller than its encoded form, so only a larger declaration is suspect.
inline constexpr int64_t NZB_SIZE_ALLOWANCE = int64_t{4} << 10;

/// What the NZB and earlier articles of the same file say about the article. A zero field is
/// unknown and is not checked. Checked before any sink call.
struct ArticleExpectation
{
	int64_t encodedBytes{0}; // NZB bytes attribute: bounds a UU body and a yEnc header size (plus NZB_SIZE_ALLOWANCE)
	const WrittenRanges* written{nullptr}; // ranges already written for the file: this article must not overlap them
	int64_t maxFileSize{0};				   // the file's NZB sizes: bounds the header file size and the part range
};

/// Rejects an article that does not belong to the file part we asked for. Its header is
/// untrusted, so every check uses only the header values and the expectation.
bool MatchesExpectation(const ArticleMeta& meta, const ArticleExpectation& expect) noexcept;

} // namespace network::nntp

#endif // NETWORK_NNTP_ARTICLE_EXPECTATION_H
