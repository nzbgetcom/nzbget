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

#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "EmbeddedWebUi.h"

namespace
{
std::string ReadFile(const std::filesystem::path& path)
{
	std::ifstream in(path, std::ios::binary);
	std::ostringstream content;
	content << in.rdbuf();
	return content.str();
}

const std::filesystem::path SOURCE_DIR = std::filesystem::path(NZBGET_SOURCE_DIR);
} // namespace

BOOST_AUTO_TEST_SUITE(RemoteTest)

BOOST_AUTO_TEST_SUITE(EmbeddedWebUiSuite)

// Every file of the "webui" folder is built in and unpacks to exactly the file in the source tree.
BOOST_AUTO_TEST_CASE(EveryWebUiFileIsBuiltInUnchanged)
{
	if (!EmbeddedWebUi::IsAvailable())
	{
		BOOST_TEST_MESSAGE("built with EMBED_WEBUI=OFF, nothing to check");
		return;
	}

	const std::filesystem::path webuiDir = SOURCE_DIR / "webui";
	size_t checked = 0;
	for (const auto& entry : std::filesystem::recursive_directory_iterator(webuiDir))
	{
		if (!entry.is_regular_file() || entry.path().filename().string().starts_with("."))
		{
			continue;
		}

		const std::string relPath = entry.path().lexically_relative(webuiDir).generic_string();
		const EmbeddedWebUi::Asset* asset = EmbeddedWebUi::FindWebFile(relPath);
		BOOST_REQUIRE_MESSAGE(asset, "not built in: " << relPath);

		std::string content;
		BOOST_REQUIRE(EmbeddedWebUi::Unpack(*asset, content));
		const std::string expected = ReadFile(entry.path());
		BOOST_CHECK_MESSAGE(content == expected, "content differs: " << relPath);
		BOOST_CHECK_EQUAL(asset->originalSize, expected.size());
		BOOST_CHECK_EQUAL(std::strlen(asset->etag), 16U);
		++checked;
	}

	// The table holds exactly the files of the folder, nothing more.
	BOOST_CHECK_EQUAL(checked, EmbeddedWebUi::Data::FILE_COUNT);
}

// The lookup is a binary search, so the table must be sorted by path.
BOOST_AUTO_TEST_CASE(FileTableIsSorted)
{
	for (size_t i = 1; i < EmbeddedWebUi::Data::FILE_COUNT; ++i)
	{
		BOOST_CHECK(std::string_view(EmbeddedWebUi::Data::FILES[i - 1].path) <
					std::string_view(EmbeddedWebUi::Data::FILES[i].path));
	}
}

BOOST_AUTO_TEST_CASE(FindWebFileLookups)
{
	if (!EmbeddedWebUi::IsAvailable())
	{
		return;
	}

	BOOST_CHECK(EmbeddedWebUi::FindWebFile("index.html"));
	// a leading '/' as in the URL is ignored
	BOOST_CHECK_EQUAL(EmbeddedWebUi::FindWebFile("/lib/jquery.js"), EmbeddedWebUi::FindWebFile("lib/jquery.js"));

	BOOST_CHECK(!EmbeddedWebUi::FindWebFile(""));
	BOOST_CHECK(!EmbeddedWebUi::FindWebFile("/"));
	BOOST_CHECK(!EmbeddedWebUi::FindWebFile("does-not-exist.js"));
	BOOST_CHECK(!EmbeddedWebUi::FindWebFile("INDEX.HTML"));
	BOOST_CHECK(!EmbeddedWebUi::FindWebFile("../nzbget.conf"));
	// the configuration template is built in, but never one of the web files
	BOOST_CHECK(!EmbeddedWebUi::FindWebFile("nzbget.conf"));
}

// Stored files are gzip streams without a time stamp, so builds of the same sources are identical.
BOOST_AUTO_TEST_CASE(GzippedFilesHaveNoTimestamp)
{
	for (size_t i = 0; i < EmbeddedWebUi::Data::FILE_COUNT; ++i)
	{
		const EmbeddedWebUi::Asset& asset = EmbeddedWebUi::Data::FILES[i];
		if (!asset.gzipped)
		{
			continue;
		}
		BOOST_REQUIRE_GT(asset.size, 10U);
		BOOST_CHECK_EQUAL(asset.data[0], 0x1f);
		BOOST_CHECK_EQUAL(asset.data[1], 0x8b);
		BOOST_CHECK_MESSAGE(asset.data[4] == 0 && asset.data[5] == 0 && asset.data[6] == 0 && asset.data[7] == 0,
							"gzip time stamp set in " << asset.path);
	}
}

// The settings page falls back to the built-in template when no template file can be read.
BOOST_AUTO_TEST_CASE(ConfigTemplateIsBuiltInUnchanged)
{
	if (!EmbeddedWebUi::IsAvailable())
	{
		return;
	}

	const EmbeddedWebUi::Asset* templ = EmbeddedWebUi::GetConfigTemplate();
	BOOST_REQUIRE(templ);
	std::string content;
	BOOST_REQUIRE(EmbeddedWebUi::Unpack(*templ, content));
	BOOST_CHECK(content == ReadFile(SOURCE_DIR / "nzbget.conf"));
}

// A damaged gzip stream is reported, not passed on half unpacked.
BOOST_AUTO_TEST_CASE(UnpackRejectsDamagedData)
{
	const unsigned char notGzip[] = {'n', 'o', 't', ' ', 'g', 'z', 'i', 'p'};
	const EmbeddedWebUi::Asset broken{"broken.js", notGzip, sizeof(notGzip), 100, true, "0000000000000000"};
	std::string content = "previous";
	BOOST_CHECK(!EmbeddedWebUi::Unpack(broken, content));
	BOOST_CHECK(content.empty());

	const EmbeddedWebUi::Asset plain{"plain.txt", notGzip, sizeof(notGzip), sizeof(notGzip), false, "0000000000000000"};
	BOOST_CHECK(EmbeddedWebUi::Unpack(plain, content));
	BOOST_CHECK_EQUAL(content, "not gzip");
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE_END()
