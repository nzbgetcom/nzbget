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

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <boost/test/unit_test.hpp>

#include "OpenFiles.h"

namespace fs = std::filesystem;

BOOST_AUTO_TEST_SUITE(OpenFilesSuite)

namespace
{

fs::path TestFile(const char* name, size_t size)
{
	const fs::path dir = fs::temp_directory_path() / "nzbget-open-files";
	fs::create_directories(dir);
	const fs::path path = dir / name;
	std::ofstream(path, std::ios::binary | std::ios::trunc).close();
	fs::resize_file(path, size);
	return path;
}

std::string ReadAll(const fs::path& path)
{
	std::ifstream in(path, std::ios::binary);
	return std::string(std::istreambuf_iterator<char>(in), {});
}

} // namespace

BOOST_AUTO_TEST_CASE(OpenFiles_SameFileReturnsTheSameHandle)
{
	const fs::path path = TestFile("same.bin", 4);
	disk::OpenFiles files;
	std::string errmsg;

	auto first = files.Acquire(1, path.string().c_str(), errmsg);
	auto second = files.Acquire(1, path.string().c_str(), errmsg);

	BOOST_REQUIRE(first);
	BOOST_CHECK(first == second);
}

// Racing Acquire calls for one file must all get the same handle: the losers drop theirs and share the winner's.
BOOST_AUTO_TEST_CASE(OpenFiles_ConcurrentAcquireSharesOneHandle)
{
	const fs::path path = TestFile("concurrent.bin", 4);
	disk::OpenFiles files;
	std::vector<std::shared_ptr<disk::PositionalFile>> handles(8);
	std::vector<std::thread> threads;
	for (size_t i = 0; i < handles.size(); ++i)
	{
		threads.emplace_back(
			[&files, &handles, &path, i]
			{
				std::string errmsg;
				handles[i] = files.Acquire(7, path.string().c_str(), errmsg);
			});
	}
	for (auto& thread : threads)
	{
		thread.join();
	}

	BOOST_REQUIRE(handles[0]);
	BOOST_CHECK(std::ranges::all_of(handles, [&](const auto& handle) { return handle == handles[0]; }));
}

BOOST_AUTO_TEST_CASE(OpenFiles_CloseMakesNextAcquireOpenAgain)
{
	const fs::path path = TestFile("reopen.bin", 4);
	disk::OpenFiles files;
	std::string errmsg;

	auto first = files.Acquire(1, path.string().c_str(), errmsg);
	files.Close(1);
	auto second = files.Acquire(1, path.string().c_str(), errmsg);

	BOOST_REQUIRE(second);
	BOOST_CHECK(first != second);
	const std::string data = "ab";
	BOOST_CHECK(second->WriteAt(1, data.data(), data.size()));
	second.reset();
	first.reset();
	BOOST_CHECK_EQUAL(ReadAll(path), std::string("\0ab\0", 4));
}

BOOST_AUTO_TEST_CASE(OpenFiles_EvictedHandleStaysWritableForItsHolder)
{
	const fs::path first = TestFile("evict-first.bin", 2);
	const fs::path second = TestFile("evict-second.bin", 2);
	disk::OpenFiles files(1);
	std::string errmsg;

	auto held = files.Acquire(1, first.string().c_str(), errmsg);
	auto other = files.Acquire(2, second.string().c_str(), errmsg);
	BOOST_REQUIRE(held);
	BOOST_REQUIRE(other);

	const auto reopened = files.Acquire(1, first.string().c_str(), errmsg);
	BOOST_CHECK(reopened && reopened != held);
	const std::string data = "zz";
	BOOST_CHECK(held->WriteAt(0, data.data(), data.size()));
}

// A hit makes a file the most recently used, so the next eviction takes the other one.
BOOST_AUTO_TEST_CASE(OpenFiles_EvictsLeastRecentlyUsed)
{
	const fs::path a = TestFile("lru-a.bin", 2);
	const fs::path b = TestFile("lru-b.bin", 2);
	const fs::path c = TestFile("lru-c.bin", 2);
	disk::OpenFiles files(2);
	std::string errmsg;

	auto fileA = files.Acquire(1, a.string().c_str(), errmsg);
	auto fileB = files.Acquire(2, b.string().c_str(), errmsg);
	BOOST_REQUIRE(fileA);
	BOOST_REQUIRE(fileB);
	BOOST_CHECK(files.Acquire(1, a.string().c_str(), errmsg) == fileA);
	BOOST_REQUIRE(files.Acquire(3, c.string().c_str(), errmsg));

	BOOST_CHECK(files.Acquire(1, a.string().c_str(), errmsg) == fileA);
	BOOST_CHECK(files.Acquire(2, b.string().c_str(), errmsg) != fileB);
}

BOOST_AUTO_TEST_CASE(OpenFiles_ZeroLimitIsRaisedToOne)
{
	const fs::path first = TestFile("zero-first.bin", 2);
	const fs::path second = TestFile("zero-second.bin", 2);
	disk::OpenFiles files(0);
	std::string errmsg;

	BOOST_REQUIRE(files.Acquire(1, first.string().c_str(), errmsg));
	BOOST_CHECK(files.Acquire(2, second.string().c_str(), errmsg));
}

// The registry gives its handle to the caller, which decides where the last reference is dropped.
BOOST_AUTO_TEST_CASE(OpenFiles_ReleaseHandsOverHandleStillOpen)
{
	const fs::path path = TestFile("release.bin", 2);
	disk::OpenFiles files;
	std::string errmsg;

	auto held = files.Acquire(1, path.string().c_str(), errmsg);
	auto released = files.Release(1);

	BOOST_REQUIRE(released);
	BOOST_CHECK(released == held);
	held.reset();
	const std::string data = "ab";
	BOOST_CHECK(released->WriteAt(0, data.data(), data.size()));
	BOOST_CHECK(files.Release(1) == nullptr);
}

BOOST_AUTO_TEST_CASE(OpenFiles_MissingFileReturnsNullWithMessage)
{
	const fs::path path = TestFile("present.bin", 1);
	fs::remove(path);
	disk::OpenFiles files;
	std::string errmsg;

	BOOST_CHECK(files.Acquire(1, path.string().c_str(), errmsg) == nullptr);
	BOOST_CHECK(!errmsg.empty());
}

BOOST_AUTO_TEST_CASE(OpenFiles_CloseAllForgetsEveryFile)
{
	const fs::path path = TestFile("close-all.bin", 2);
	disk::OpenFiles files;
	std::string errmsg;

	auto before = files.Acquire(1, path.string().c_str(), errmsg);
	files.CloseAll();
	auto after = files.Acquire(1, path.string().c_str(), errmsg);

	BOOST_REQUIRE(after);
	BOOST_CHECK(before != after);
}

BOOST_AUTO_TEST_SUITE_END()
