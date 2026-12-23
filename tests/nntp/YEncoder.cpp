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
#include <fstream>
#include <string>

#include "YEncoder.h"

BOOST_AUTO_TEST_SUITE(NNTPTest)

// The test server's article must be consistent: the trailer repeats the part number of the header,
// because strict yEnc decoders reject a multipart article whose =yend part differs from =ybegin part.
BOOST_AUTO_TEST_CASE(YEncoder_TrailerRepeatsHeaderPartNumber)
{
	const fs::path file = fs::temp_directory_path() / "nzbget-yencoder-part.bin";
	{
		std::ofstream out(file, std::ios::binary);
		out << std::string(300, 'a');
	}

	std::string article;
	YEncoder encoder(file.string().c_str(), 3, 0, 300,
					 [&article](const char* buf, int size) { article.append(buf, size); });
	CString errmsg;
	BOOST_REQUIRE(encoder.OpenFile(errmsg));
	encoder.WriteSegment();
	fs::remove(file);

	BOOST_CHECK(article.find("=ybegin part=3 ") != std::string::npos);
	BOOST_CHECK(article.find("=yend size=300 part=3 ") != std::string::npos);
}

BOOST_AUTO_TEST_SUITE_END()
