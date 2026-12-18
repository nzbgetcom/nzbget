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

#include <boost/test/unit_test.hpp>

#include "ArticleExpectation.h"

BOOST_AUTO_TEST_SUITE(ArticleExpectationSuite)

using network::nntp::ArticleExpectation;
using network::nntp::ArticleFormat;
using network::nntp::ArticleMeta;
using network::nntp::MAX_ARTICLE_BYTES;
using network::nntp::MatchesExpectation;
using network::nntp::NZB_SIZE_ALLOWANCE;
using network::nntp::WrittenRanges;

namespace
{

ArticleMeta Yenc(int64_t offset, int64_t size, int64_t fileSize)
{
	ArticleMeta meta;
	meta.format = ArticleFormat::Yenc;
	meta.offset = offset;
	meta.size = size;
	meta.fileSize = fileSize;
	return meta;
}

} // namespace

BOOST_AUTO_TEST_CASE(ArticleExpectation_RawArticleIsNotChecked)
{
	ArticleMeta meta;
	meta.format = ArticleFormat::Raw;
	meta.offset = -1;
	meta.size = MAX_ARTICLE_BYTES + 1;
	BOOST_CHECK(MatchesExpectation(meta, ArticleExpectation{}));
}

BOOST_AUTO_TEST_CASE(ArticleExpectation_NegativeOffsetOrSizeRejected)
{
	BOOST_CHECK(!MatchesExpectation(Yenc(-1, 10, 0), ArticleExpectation{}));
	BOOST_CHECK(!MatchesExpectation(Yenc(0, -1, 0), ArticleExpectation{}));
}

BOOST_AUTO_TEST_CASE(ArticleExpectation_SizeAboveArticleCeilingRejected)
{
	BOOST_CHECK(MatchesExpectation(Yenc(0, MAX_ARTICLE_BYTES, 0), ArticleExpectation{}));
	BOOST_CHECK(!MatchesExpectation(Yenc(0, MAX_ARTICLE_BYTES + 1, 0), ArticleExpectation{}));
}

// The declared yEnc size may exceed the NZB bytes attribute by exactly NZB_SIZE_ALLOWANCE, no more.
BOOST_AUTO_TEST_CASE(ArticleExpectation_YencSizeIsBoundedByNzbBytesPlusAllowance)
{
	ArticleExpectation expect;
	expect.encodedBytes = 1000;
	BOOST_CHECK(MatchesExpectation(Yenc(0, 1000 + NZB_SIZE_ALLOWANCE, 0), expect));
	BOOST_CHECK(!MatchesExpectation(Yenc(0, 1000 + NZB_SIZE_ALLOWANCE + 1, 0), expect));
}

// A zero NZB bytes attribute means unknown, so the declared size is not checked against it.
BOOST_AUTO_TEST_CASE(ArticleExpectation_UnknownNzbBytesIsNotChecked)
{
	BOOST_CHECK(MatchesExpectation(Yenc(0, 1000000, 0), ArticleExpectation{}));
}

// A UU article is bounded by the sink, not by the yEnc declared size check.
BOOST_AUTO_TEST_CASE(ArticleExpectation_UuArticleIsNotBoundedByYencAllowance)
{
	ArticleExpectation expect;
	expect.encodedBytes = 100;
	ArticleMeta meta = Yenc(0, 100 + NZB_SIZE_ALLOWANCE + 1, 0);
	meta.format = ArticleFormat::Ux;
	BOOST_CHECK(MatchesExpectation(meta, expect));
}

BOOST_AUTO_TEST_CASE(ArticleExpectation_FileSizeAboveNzbMaximumRejected)
{
	ArticleExpectation expect;
	expect.maxFileSize = 500;
	BOOST_CHECK(MatchesExpectation(Yenc(0, 10, 500), expect));
	BOOST_CHECK(!MatchesExpectation(Yenc(0, 10, 501), expect));
}

// The article must end inside the bound: the check subtracts the offset, so a huge offset cannot overflow it.
BOOST_AUTO_TEST_CASE(ArticleExpectation_ArticleEndingPastBoundRejectedWithoutOverflow)
{
	ArticleExpectation expect;
	expect.maxFileSize = 1000;
	BOOST_CHECK(MatchesExpectation(Yenc(900, 100, 0), expect));
	BOOST_CHECK(!MatchesExpectation(Yenc(900, 101, 0), expect));
	BOOST_CHECK(!MatchesExpectation(Yenc(INT64_MAX - 1, 10, 0), expect));
}

// Only a single-part header declares the whole file: a multipart part size is not a file bound.
BOOST_AUTO_TEST_CASE(ArticleExpectation_MultipartHeaderSizeIsNotFileBound)
{
	ArticleMeta meta = Yenc(0, 10, 100);
	meta.multipart = true;
	ArticleExpectation expect;
	expect.maxFileSize = 1000;
	BOOST_CHECK(MatchesExpectation(meta, expect));
	BOOST_CHECK(!MatchesExpectation(Yenc(200, 10, 100), expect));
}

// An article starting exactly at the bound is past the file: the size check must reject it.
BOOST_AUTO_TEST_CASE(ArticleExpectation_ArticleStartingAtBoundRejected)
{
	ArticleExpectation expect;
	expect.maxFileSize = 1000;
	BOOST_CHECK(!MatchesExpectation(Yenc(1000, 1, 0), expect));
}

// The written range is half-open, so an article starting where a range ends does not overlap it.
BOOST_AUTO_TEST_CASE(ArticleExpectation_AdjacentWrittenRangeAccepted)
{
	WrittenRanges written;
	written.Add(0, 100);
	ArticleExpectation expect;
	expect.maxFileSize = 1000;
	expect.written = &written;
	BOOST_CHECK(MatchesExpectation(Yenc(100, 10, 0), expect));
}

// Without a file bound the overlap check is skipped, so a written range alone does not reject an article.
BOOST_AUTO_TEST_CASE(ArticleExpectation_OverlapNotCheckedWithoutFileBound)
{
	WrittenRanges written;
	written.Add(0, 100);
	ArticleExpectation expect;
	expect.written = &written;
	BOOST_CHECK(MatchesExpectation(Yenc(50, 10, 0), expect));
}

BOOST_AUTO_TEST_CASE(ArticleExpectation_OverlapWithWrittenRangeRejected)
{
	WrittenRanges written;
	written.Add(0, 100);
	ArticleExpectation expect;
	expect.maxFileSize = 1000;
	expect.written = &written;
	BOOST_CHECK(!MatchesExpectation(Yenc(50, 10, 0), expect));
	BOOST_CHECK(MatchesExpectation(Yenc(500, 10, 0), expect));
}

BOOST_AUTO_TEST_SUITE_END()
