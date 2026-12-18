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

#include <csignal>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <thread>
#include <vector>

#ifndef WIN32
#include <sys/resource.h>
#endif

#include <boost/test/unit_test.hpp>

#include "PositionalFile.h"

namespace fs = std::filesystem;

BOOST_AUTO_TEST_SUITE(PositionalFileSuite)

namespace
{

fs::path TestFile(const char* name)
{
	const fs::path dir = fs::temp_directory_path() / "nzbget-positional-file";
	fs::create_directories(dir);
	return dir / name;
}

// A preallocated file of the given size, as CreateOutputFile leaves it before the first article.
void CreateFilled(const fs::path& path, size_t size)
{
	std::ofstream(path, std::ios::binary | std::ios::trunc).close();
	fs::resize_file(path, size);
}

std::string ReadAll(const fs::path& path)
{
	std::ifstream in(path, std::ios::binary);
	return std::string(std::istreambuf_iterator<char>(in), {});
}

} // namespace

BOOST_AUTO_TEST_CASE(PositionalFile_WritesLandAtTheirOffsetsOutOfOrder)
{
	const fs::path path = TestFile("out-of-order.bin");
	CreateFilled(path, 30);
	std::string errmsg;
	disk::PositionalFile file;
	BOOST_REQUIRE(file.Open(path.string().c_str(), errmsg));

	const std::string b = "bbbbbbbbbb";
	const std::string a = "aaaaaaaaaa";
	const std::string c = "cccccccccc";
	BOOST_CHECK(file.WriteAt(10, b.data(), b.size()));
	BOOST_CHECK(file.WriteAt(0, a.data(), a.size()));
	BOOST_CHECK(file.WriteAt(20, c.data(), c.size()));
	file.Close();

	BOOST_CHECK_EQUAL(ReadAll(path), a + b + c);
}

BOOST_AUTO_TEST_CASE(PositionalFile_OverwriteChangesOnlyItsRange)
{
	const fs::path path = TestFile("overwrite.bin");
	CreateFilled(path, 9);
	std::string errmsg;
	disk::PositionalFile file;
	BOOST_REQUIRE(file.Open(path.string().c_str(), errmsg));

	const std::string xxx = "XXX";
	BOOST_CHECK(file.WriteAt(3, xxx.data(), xxx.size()));
	file.Close();

	BOOST_CHECK_EQUAL(ReadAll(path), std::string("\0\0\0XXX\0\0\0", 9));
}

BOOST_AUTO_TEST_CASE(PositionalFile_ConcurrentDisjointRangesAllLand)
{
	const fs::path path = TestFile("concurrent.bin");
	const size_t threads = 4;
	const size_t chunk = 64 * 1024;
	CreateFilled(path, threads * chunk);
	std::string errmsg;
	disk::PositionalFile file;
	BOOST_REQUIRE(file.Open(path.string().c_str(), errmsg));

	std::vector<std::thread> writers;
	// Not vector<bool>: its bits share words, so writers on different threads would race.
	std::vector<char> ok(threads, 0);
	for (size_t t = 0; t < threads; ++t)
	{
		writers.emplace_back(
			[&file, &ok, t, chunk]
			{
				const std::string data(chunk, static_cast<char>('a' + t));
				ok[t] = file.WriteAt(static_cast<int64_t>(t * chunk), data.data(), data.size()) ? 1 : 0;
			});
	}
	for (std::thread& writer : writers)
	{
		writer.join();
	}
	file.Close();

	for (char written : ok)
	{
		BOOST_CHECK_EQUAL(written, 1);
	}
	std::string expected;
	for (size_t t = 0; t < threads; ++t)
	{
		expected += std::string(chunk, static_cast<char>('a' + t));
	}
	BOOST_CHECK(ReadAll(path) == expected);
}

BOOST_AUTO_TEST_CASE(PositionalFile_WriteBeyondEndExtendsFile)
{
	const fs::path path = TestFile("extend.bin");
	CreateFilled(path, 0);
	std::string errmsg;
	disk::PositionalFile file;
	BOOST_REQUIRE(file.Open(path.string().c_str(), errmsg));

	const std::string tail = "end";
	BOOST_CHECK(file.WriteAt(5, tail.data(), tail.size()));
	file.Close();

	BOOST_CHECK_EQUAL(ReadAll(path), std::string("\0\0\0\0\0end", 8));
}

BOOST_AUTO_TEST_CASE(PositionalFile_EmptyWriteSucceedsWithoutTouchingFile)
{
	const fs::path path = TestFile("empty-write.bin");
	CreateFilled(path, 4);
	std::string errmsg;
	disk::PositionalFile file;
	BOOST_REQUIRE(file.Open(path.string().c_str(), errmsg));

	BOOST_CHECK(file.WriteAt(2, "", 0));
	file.Close();

	BOOST_CHECK_EQUAL(fs::file_size(path), 4U);
}

BOOST_AUTO_TEST_CASE(PositionalFile_OffsetPlusSizeOverflowIsRejected)
{
	const fs::path path = TestFile("overflow.bin");
	CreateFilled(path, 4);
	std::string errmsg;
	disk::PositionalFile file;
	BOOST_REQUIRE(file.Open(path.string().c_str(), errmsg));

	const std::string data = "xx";
	BOOST_CHECK(!file.WriteAt(std::numeric_limits<int64_t>::max(), data.data(), data.size()));
	file.Close();
}

BOOST_AUTO_TEST_CASE(PositionalFile_ReopenClosesThePreviousFile)
{
	const fs::path first = TestFile("reopen-first.bin");
	const fs::path second = TestFile("reopen-second.bin");
	CreateFilled(first, 2);
	CreateFilled(second, 2);
	std::string errmsg;
	disk::PositionalFile file;
	BOOST_REQUIRE(file.Open(first.string().c_str(), errmsg));
	BOOST_REQUIRE(file.Open(second.string().c_str(), errmsg));

	const std::string data = "zz";
	BOOST_CHECK(file.WriteAt(0, data.data(), data.size()));
	file.Close();

	BOOST_CHECK_EQUAL(ReadAll(first), std::string("\0\0", 2));
	BOOST_CHECK_EQUAL(ReadAll(second), "zz");
}

BOOST_AUTO_TEST_CASE(PositionalFile_WriteAfterCloseFails)
{
	const fs::path path = TestFile("closed.bin");
	CreateFilled(path, 4);
	std::string errmsg;
	disk::PositionalFile file;
	BOOST_REQUIRE(file.Open(path.string().c_str(), errmsg));
	file.Close();

	const std::string data = "x";
	BOOST_CHECK(!file.IsOpen());
	BOOST_CHECK(!file.WriteAt(0, data.data(), data.size()));
}

BOOST_AUTO_TEST_CASE(PositionalFile_OpenMissingFileFailsWithMessage)
{
	const fs::path path = TestFile("missing.bin");
	fs::remove(path);
	std::string errmsg;
	disk::PositionalFile file;

	BOOST_CHECK(!file.Open(path.string().c_str(), errmsg));
	BOOST_CHECK(!file.IsOpen());
	BOOST_CHECK(!errmsg.empty());
}

BOOST_AUTO_TEST_CASE(PositionalFile_NegativeOffsetIsRejected)
{
	const fs::path path = TestFile("negative.bin");
	CreateFilled(path, 4);
	std::string errmsg;
	disk::PositionalFile file;
	BOOST_REQUIRE(file.Open(path.string().c_str(), errmsg));

	const std::string data = "x";
	BOOST_CHECK(!file.WriteAt(-1, data.data(), data.size()));
	file.Close();
}

#ifndef WIN32
// A write past the file size limit fails: the error comes back through WriteAt's result.
BOOST_AUTO_TEST_CASE(PositionalFile_OffsetAboveTwoGiBLands)
{
	const fs::path path = TestFile("above-2gib.bin");
	CreateFilled(path, 0);
	std::string errmsg;
	disk::PositionalFile file;
	BOOST_REQUIRE(file.Open(path.string().c_str(), errmsg));

	const int64_t offset = int64_t(3) << 30;
	const std::string tail = "end";
	BOOST_CHECK(file.WriteAt(offset, tail.data(), tail.size()));
	file.Close();

	BOOST_CHECK_EQUAL(fs::file_size(path), static_cast<uintmax_t>(offset) + tail.size());
}

BOOST_AUTO_TEST_CASE(PositionalFile_WriteBeyondFileSizeLimitFails)
{
	const fs::path path = TestFile("size-limit.bin");
	CreateFilled(path, 0);
	std::string errmsg;
	disk::PositionalFile file;
	BOOST_REQUIRE(file.Open(path.string().c_str(), errmsg));

	// Everything that can fail before the limit is set runs above, so the restore below always runs.
	rlimit saved{};
	BOOST_REQUIRE_EQUAL(getrlimit(RLIMIT_FSIZE, &saved), 0);
	const auto savedHandler = std::signal(SIGXFSZ, SIG_IGN);
	rlimit limit{1 << 20, saved.rlim_max};
	BOOST_REQUIRE_EQUAL(setrlimit(RLIMIT_FSIZE, &limit), 0);

	const std::string data(2 << 20, 'x');
	const bool ok = file.WriteAt(0, data.data(), data.size());
	file.Close();

	setrlimit(RLIMIT_FSIZE, &saved);
	std::signal(SIGXFSZ, savedHandler);
	BOOST_CHECK(!ok);
}
#endif

// Close reports success for an open file, and a second Close has nothing to report.
BOOST_AUTO_TEST_CASE(PositionalFile_CloseReportsSuccess)
{
	const fs::path path = TestFile("close-reports.bin");
	CreateFilled(path, 4);
	std::string errmsg;
	disk::PositionalFile file;
	BOOST_REQUIRE(file.Open(path.string().c_str(), errmsg));

	BOOST_CHECK(file.Close());
	BOOST_CHECK(file.Close());
}

BOOST_AUTO_TEST_SUITE_END()
