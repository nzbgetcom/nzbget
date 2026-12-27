/*
 *  This file is part of nzbget. See <https://nzbget.com>.
 *
 *  Copyright (C) 2025-2026 Denis <denis@nzbget.com>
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
#include "Unpack.h"
#include "Options.h"
#include "FileSystem.h"

using namespace Unpack;

BOOST_AUTO_TEST_SUITE(UtilTest)

BOOST_AUTO_TEST_CASE(IsSupportedTests)
{
	BOOST_CHECK(SevenZip::IsSupported("Unpack.7z"));
	BOOST_CHECK(SevenZip::IsSupported("Unpack.zip"));
	BOOST_CHECK(SevenZip::IsSupported("Unpack.tar"));
	BOOST_CHECK(SevenZip::IsSupported("Unpack.gz"));
	BOOST_CHECK(SevenZip::IsSupported("Unpack.bz2"));

	BOOST_CHECK(SevenZip::IsSupported("Unpack.tar.gz"));
	BOOST_CHECK(SevenZip::IsSupported("Unpack.tgz"));
	BOOST_CHECK(SevenZip::IsSupported("Unpack.txz"));

	BOOST_CHECK(SevenZip::IsSupported("Unpack.7z.001"));

	BOOST_CHECK(SevenZip::IsSupported("Unpack.ZIP"));
	BOOST_CHECK(SevenZip::IsSupported("DATA.TXZ"));

	BOOST_CHECK(!SevenZip::IsSupported("Unpack.7z.002"));
	BOOST_CHECK(!SevenZip::IsSupported("document.docx"));
	BOOST_CHECK(!SevenZip::IsSupported("image.jpg"));
	BOOST_CHECK(!SevenZip::IsSupported("Unpack.zip.bak"));

	BOOST_CHECK(Unrar::IsSupported("Unpack.rar"));
	BOOST_CHECK(Unrar::IsSupported("Unpack.part1.rar"));
	BOOST_CHECK(Unrar::IsSupported("Unpack.part01.rar"));
	BOOST_CHECK(Unrar::IsSupported("Unpack.part001.rar"));

	BOOST_CHECK(Unrar::IsSupported("Unpack.RAR"));
	BOOST_CHECK(Unrar::IsSupported("DATA.Part1.Rar"));

	BOOST_CHECK(!Unrar::IsSupported("Unpack.r01"));
	BOOST_CHECK(!Unrar::IsSupported("Unpack.part2.rar"));
	BOOST_CHECK(!Unrar::IsSupported("Unpack.zip"));
	BOOST_CHECK(!Unrar::IsSupported("not_an_Unpack.txt"));
	BOOST_CHECK(!Unrar::IsSupported("Unpack.tar.gz"));
	BOOST_CHECK(!Unrar::IsSupported("Unpack.rar.bak"));

	BOOST_CHECK(!Unrar::IsSupported("Архив.r01"));
	BOOST_CHECK(!Unrar::IsSupported("Архив.part2.rar"));
	BOOST_CHECK(!Unrar::IsSupported("Архив.zip"));

	BOOST_CHECK(!SevenZip::IsSupported("noextension"));

	BOOST_CHECK(!SevenZip::IsSupported("/some/path/"));

	BOOST_CHECK(SevenZip::IsSupported("archive.nzb.zip"));
	BOOST_CHECK(SevenZip::IsSupported("archive.tar.gz"));
	BOOST_CHECK(!SevenZip::IsSupported("archive.tar.gz.bak"));

	BOOST_CHECK(!Unrar::IsSupported("archive.part02.rar"));
	BOOST_CHECK(Unrar::IsSupported("/path/with/spaces/Unpack.part001.RAR"));

	BOOST_CHECK(SevenZip::IsSupported(fs::path("/tmp/archive.TGZ")));
	BOOST_CHECK(Unrar::IsSupported(fs::path("/tmp/Unpack.part1.rar")));

	BOOST_CHECK(Unrar::IsSupported("Архив.part001.rar"));

	BOOST_CHECK(SevenZip::IsSupported("archive.tar.bz2"));
	BOOST_CHECK(!SevenZip::IsSupported("archive.tar.bz2.backup"));
}

BOOST_AUTO_TEST_CASE(MakeExtractorUnsupportedTest)
{
	BOOST_CHECK(MakeExtractor("file.txt", "/tmp/out", "", OverwriteMode::Skip) == nullptr);
}

class TestExtractor : public ExtractorBase
{
public:
	using ExtractorBase::ExtractorBase;
	std::string TestPassword() const { return MakePassword(); }
	ScriptController::ArgList MakeArgs() const override { return {}; }
	bool DecodeExitCode([[maybe_unused]] int ec) const override { return true; }
};

BOOST_AUTO_TEST_CASE(MakePasswordTest)
{
	TestExtractor noPass("tool", "archive", "out", "", OverwriteMode::Skip);
	BOOST_CHECK_EQUAL(noPass.TestPassword(), "-p-");

	TestExtractor withPass("tool", "archive", "out", "mysecret", OverwriteMode::Skip);
	BOOST_CHECK_EQUAL(withPass.TestPassword(), "-pmysecret");

	TestExtractor passWithSpaces("tool", "archive", "out", "pass with space", OverwriteMode::Skip);
	BOOST_CHECK_EQUAL(passWithSpaces.TestPassword(), "-ppass with space");
}

#ifndef WIN32
// A program that crashed or was killed, for example because the memory was full, was taken for a success. After that the
// archive was deleted.
BOOST_AUTO_TEST_CASE(KilledProgramIsNoSuccess)
{
	Options options(nullptr, nullptr);
	g_Options = &options;

	const fs::path dir = fs::temp_directory_path() / "nzbget-killed-program";
	fs::create_directories(dir);
	const fs::path tool = dir / "7z";
	const auto extract = [&](const char* command)
	{
		std::ofstream(tool) << "#!/bin/sh\n" << command << "\n";
		fs::permissions(tool, fs::perms::owner_all);
		return Unpack::SevenZip(tool, dir / "test.7z", dir / "out", "", Unpack::OverwriteMode::Overwrite).Extract();
	};

	BOOST_CHECK(extract("exit 0"));
	BOOST_CHECK(!extract("exit 2"));
	BOOST_CHECK(!extract("kill -9 $$"));

	fs::remove_all(dir);
}
#endif

BOOST_AUTO_TEST_SUITE_END()
