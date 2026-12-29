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

#include "WebDownloader.h"

BOOST_AUTO_TEST_SUITE(RemoteTest)

namespace
{

class WebDownloaderHeaderTester final : public WebDownloader
{
public:
	void ParseHeader(const char* line) { ProcessHeader(line); }
};

}

BOOST_AUTO_TEST_CASE(DownloaderContentLength)
{
	WebDownloaderHeaderTester downloader;
	downloader.ParseHeader("Content-Length:5");
	BOOST_CHECK(downloader.GetConfirmedLength());
}

BOOST_AUTO_TEST_CASE(DownloaderMalformedLength)
{
	WebDownloaderHeaderTester downloader;
	downloader.ParseHeader("Content-Length: abc");
	BOOST_CHECK(!downloader.GetConfirmedLength());
}

BOOST_AUTO_TEST_SUITE_END()
