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

#include <boost/test/unit_test.hpp>

#include "DownloadInfo.h"

BOOST_AUTO_TEST_SUITE(QueueTest)

BOOST_AUTO_TEST_CASE(FileInfo_ValidFilenameIsNotTooLong)
{
	const auto valid = [](const std::string& name)
	{
		FileInfo file;
		file.SetFilename(name);
		file.MakeValidFilename();
		return std::string(file.GetFilename());
	};
	const std::string longest = std::string(236, 'a') + ".mkv";
	BOOST_CHECK_EQUAL(valid(longest), longest);
	BOOST_CHECK_EQUAL(valid("What?.mkv"), "What_.mkv");

	const std::string one = valid(std::string(300, 'a') + "1.mkv");
	const std::string two = valid(std::string(300, 'a') + "2.mkv");
	BOOST_CHECK(one != two);
	for (const std::string& name : {one, two})
	{
		BOOST_CHECK(name.size() <= 240);
		BOOST_CHECK(name.ends_with(".mkv"));
	}

	// Windows counts characters, the others bytes.
	std::string umlauts;
	for (int i = 0; i < 150; i++)
	{
		umlauts += "\xc3\xa4";
	}
#ifdef WIN32
	BOOST_CHECK_EQUAL(valid(umlauts + ".mkv"), umlauts + ".mkv");
#else
	BOOST_CHECK(valid(umlauts + ".mkv").size() <= 240);
#endif
}

BOOST_AUTO_TEST_SUITE_END()
