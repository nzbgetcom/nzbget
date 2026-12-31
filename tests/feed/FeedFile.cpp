/*
 *  This file is part of nzbget. See <https://nzbget.com>.
 *
 *  Copyright (C) 2023-2026 Denis <denis@nzbget.com>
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
#include "FeedFile.h"
#include "FileSystem.h"

BOOST_AUTO_TEST_SUITE(FeedTest)

const fs::path CURR_DIR = fs::current_path();

BOOST_AUTO_TEST_CASE(FeedFileTest)
{
	const fs::path testFile = CURR_DIR / "feed/feed.xml";
	const std::string filename = "Crows.And.Sparrows";
	const std::string description = "   Title:     Test.Title         Added to index:     09/05/2025 14:05:12        Total Size         : 200.0 B         Weblink:     N/A";
	FeedFile file(testFile.string().c_str(), "feedName");

	BOOST_CHECK_EQUAL(file.Parse(), true);

	std::unique_ptr<FeedItemList> items = file.DetachFeedItems();
	BOOST_REQUIRE_EQUAL(items->size(), 6u);

	{
		FeedItemInfo& feedInfo = items->at(0);
		BOOST_CHECK_EQUAL(feedInfo.GetTitle(), filename);
		BOOST_CHECK_EQUAL(feedInfo.GetFilename(), filename);
		BOOST_CHECK_EQUAL(feedInfo.GetCategory(), std::string("Movies>HD"));
		BOOST_CHECK_EQUAL(feedInfo.GetTime(), 1701668883);
		BOOST_CHECK_EQUAL(feedInfo.GetEpisode(), std::string("1"));
		BOOST_CHECK_EQUAL(feedInfo.GetEpisodeNum(), 1);
		BOOST_CHECK_EQUAL(feedInfo.GetSeason(), std::string("S03"));
		BOOST_CHECK_EQUAL(feedInfo.GetSeasonNum(), 3);
		BOOST_CHECK_EQUAL(feedInfo.GetTvmazeId(), 33877);
		BOOST_CHECK_EQUAL(feedInfo.GetTvdbId(), 33877);
		BOOST_CHECK_EQUAL(feedInfo.GetRageId(), 33877);
		BOOST_CHECK_EQUAL(feedInfo.GetImdbId(), 42054);
		BOOST_CHECK_EQUAL(feedInfo.GetUrl(), std::string("https://indexer.com/getnzb/nzb.nzb"));
		BOOST_CHECK_EQUAL(feedInfo.GetDescription(), description);
		BOOST_CHECK_EQUAL(feedInfo.GetSize(), 7445312955);
	}

	{
		FeedItemInfo& feedInfo = items->at(1);
		BOOST_CHECK_EQUAL(feedInfo.GetTitle(), std::string("Deep.Path.Item"));
		BOOST_CHECK_EQUAL(feedInfo.GetCategory(), std::string("Movies>HD>4K"));
	}

	{
		FeedItemInfo& feedInfo = items->at(2);
		BOOST_CHECK_EQUAL(feedInfo.GetTitle(), std::string("Spaced.Category.Item"));
		BOOST_CHECK_EQUAL(feedInfo.GetCategory(), std::string("Movies>HD"));
	}

	{
		FeedItemInfo& feedInfo = items->at(3);
		BOOST_CHECK_EQUAL(feedInfo.GetTitle(), std::string("Empty.Category.Item"));
		BOOST_CHECK_EQUAL(feedInfo.GetCategory(), std::string(""));
	}

	{
		FeedItemInfo& feedInfo = items->at(4);
		BOOST_CHECK_EQUAL(feedInfo.GetTitle(), std::string("Preserved.Spaces.Item"));
		BOOST_CHECK_EQUAL(feedInfo.GetCategory(), std::string("My Movies"));
	}

	{
		FeedItemInfo& feedInfo = items->at(5);
		BOOST_CHECK_EQUAL(feedInfo.GetTitle(), std::string("Literal.Gt.Item"));
		BOOST_CHECK_EQUAL(feedInfo.GetCategory(), std::string("Movies > HD"));
	}

	xmlCleanupParser();
}

BOOST_AUTO_TEST_CASE(FeedFile2Test)
{
	const fs::path testFile = CURR_DIR / "feed/feed2.xml";
	const std::string filename = "[Judas] Kimi to Boku no Saigo no Senjou, Aruiwa Sekai ga Hajimaru Seisen (Our Last Crusade or the Rise of a New World) - S02E08 [1080p][HEVC x265 10bit][Multi-Subs] (Weekly)";
	const std::string description = "        Total Size         : 299.6 MB              |                                                    MultiUp    ";
	const int64 size = static_cast<int64>(std::round(299.6 * 1024 * 1024));
	FeedFile file(testFile.string().c_str(), "feedName");

	BOOST_CHECK_EQUAL(file.Parse(), true);

	std::unique_ptr<FeedItemList> items = file.DetachFeedItems();
	FeedItemInfo& feedInfo = items.get()->back();

	BOOST_CHECK_EQUAL(feedInfo.GetCategory(), std::string(""));
	BOOST_CHECK_EQUAL(feedInfo.GetTime(), 1748526661);
	BOOST_CHECK_EQUAL(feedInfo.GetEpisode(), std::string(""));
	BOOST_CHECK_EQUAL(feedInfo.GetEpisodeNum(), 0);
	BOOST_CHECK_EQUAL(feedInfo.GetSeason(), std::string(""));
	BOOST_CHECK_EQUAL(feedInfo.GetSeasonNum(), 0);
	BOOST_CHECK_EQUAL(feedInfo.GetTvmazeId(), 0);
	BOOST_CHECK_EQUAL(feedInfo.GetTvdbId(), 0);
	BOOST_CHECK_EQUAL(feedInfo.GetRageId(), 0);
	BOOST_CHECK_EQUAL(feedInfo.GetImdbId(), 0);
	BOOST_CHECK_EQUAL(feedInfo.GetUrl(), std::string("http://storage.animetosho.org/nzbs/000a9b44/%5BJudas%5D%20Kimisen%20-%20S02E08.nzb"));
	BOOST_CHECK_EQUAL(feedInfo.GetDescription(), description);
	BOOST_CHECK_EQUAL(feedInfo.GetFilename(), filename);
	BOOST_CHECK_EQUAL(feedInfo.GetTitle(), filename);
	BOOST_CHECK_EQUAL(feedInfo.GetSize(), size);

	xmlCleanupParser();
}

BOOST_AUTO_TEST_CASE(FeedFileSizeAtEndOfDescriptionTest)
{
	const fs::path testFile = CURR_DIR / "feed/feed3.xml";
	FeedFile file(fs::u8string(testFile).c_str(), "feedName");

	BOOST_CHECK_EQUAL(file.Parse(), true);

	std::unique_ptr<FeedItemList> items = file.DetachFeedItems();
	BOOST_REQUIRE_EQUAL(items->size(), 12u);
	BOOST_CHECK_EQUAL(items->at(0).GetSize(), static_cast<int64>(123));
	BOOST_CHECK_EQUAL(items->at(1).GetSize(), static_cast<int64>(456));
	BOOST_CHECK_EQUAL(items->at(2).GetSize(), static_cast<int64>(2));
	BOOST_CHECK_EQUAL(items->at(3).GetSize(), static_cast<int64>(2 * 1024 * 1024));
	BOOST_CHECK_EQUAL(items->at(4).GetSize(), static_cast<int64>(0));
	BOOST_CHECK_EQUAL(items->at(5).GetSize(), static_cast<int64>(0));
	BOOST_CHECK_EQUAL(items->at(6).GetSize(), static_cast<int64>(0));
	BOOST_CHECK_EQUAL(items->at(7).GetSize(), static_cast<int64>(0));
	BOOST_CHECK_EQUAL(items->at(8).GetSize(), static_cast<int64>(0));
	BOOST_CHECK_EQUAL(items->at(9).GetSize(), static_cast<int64>(5 * 1024 * 1024));
	BOOST_CHECK_EQUAL(items->at(10).GetSize(), static_cast<int64>(2) * 1024 * 1024 * 1024);
	BOOST_CHECK_EQUAL(items->at(11).GetSize(), static_cast<int64>(3 * 1024 * 1024));

	xmlCleanupParser();
}

BOOST_AUTO_TEST_SUITE_END()
