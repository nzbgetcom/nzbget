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

#include <filesystem>
#include <fstream>
#include <sstream>

#include "DiskState.h"
#include "FileSystem.h"
#include "Options.h"
#include "ServerPool.h"
#include "tests/network/TestSupport.h"

namespace
{

namespace stdfs = std::filesystem;

// Statistics of two servers in an own queue directory
struct StatsFixture
{
	StatsFixture() : dir("nzbget-diskstate-test-")
	{
		const std::string path = dir.Path().string();
		const std::string queueOption = "QueueDir=" + path;
		cmdOpts.push_back(queueOption.c_str());
		options = std::make_unique<Options>(&cmdOpts, nullptr);
		g_Options = options.get();

		AddServer(1, "First", "first.example.com");
		AddServer(2, "Second", "second.example.com");
	}

	~StatsFixture()
	{
		g_Options = prevOptions;
	}

	void AddServer(int id, const char* name, const char* host)
	{
		pool.AddServer(std::make_unique<NewsServer>(id, true, name, host, 563, 0, 0, "user", "pass", false, true,
			nullptr, 4, 0, 0, 0, false, Options::cvStrict, 0));
	}

	// index 0 is the sum of all servers
	static ServerVolumes Volumes(int64 total)
	{
		ServerVolumes volumes(3);
		for (size_t i = 0; i < volumes.size(); i++)
		{
			volumes[i].SetTotalBytes(total + static_cast<int64>(i));
			volumes[i].BytesPerDays()->assign(10, total);
			volumes[i].SetArticlesPerDays(ServerVolume::ArticlesArray(10));
		}
		return volumes;
	}

	bool Save(int64 total)
	{
		ServerVolumes volumes = Volumes(total);
		return diskState.SaveStats(pool.GetServers(), &volumes);
	}

	// total of all servers, -1 if loading has failed
	int64 Load()
	{
		for (NewsServer* server : pool.GetServers())
		{
			server->SetStateId(0);
		}
		ServerVolumes volumes(3);
		bool perfectMatch = false;
		return diskState.LoadStats(pool.GetServers(), &volumes, &perfectMatch) ? volumes[0].GetTotalBytes() : -1;
	}

	stdfs::path File(const char* name) const { return dir.Path() / name; }

	static std::string Content(const stdfs::path& path)
	{
		std::ifstream file(path, std::ios::binary);
		std::stringstream content;
		content << file.rdbuf();
		return content.str();
	}

	static void Write(const stdfs::path& path, const std::string& content)
	{
		std::ofstream(path, std::ios::binary) << content;
	}

	network::TempDir dir;
	Options::CmdOptList cmdOpts;
	Options* prevOptions = g_Options;
	std::unique_ptr<Options> options;
	ServerPool pool;
	DiskState diskState;
};

} // namespace

BOOST_AUTO_TEST_SUITE(QueueTest)
BOOST_FIXTURE_TEST_SUITE(DiskStateSuite, StatsFixture)

BOOST_AUTO_TEST_CASE(StatsAreSavedAndLoaded)
{
	BOOST_REQUIRE(Save(5000));
	BOOST_CHECK_EQUAL(Load(), 5000);
	BOOST_REQUIRE(Save(6000)); // replaces the existing file
	BOOST_CHECK_EQUAL(Load(), 6000);
	BOOST_CHECK(!stdfs::exists(File("stats.new")));
}

#ifdef __linux__
// Each write to /dev/full fails like on a full disk, for small files only when the buffer is flushed.
BOOST_AUTO_TEST_CASE(FullDiskKeepsTheOldFile)
{
	BOOST_REQUIRE(Save(5000));
	const std::string before = Content(File("stats"));

	stdfs::create_symlink("/dev/full", File("stats.new"));
	BOOST_CHECK(!Save(6000));
	BOOST_CHECK(Content(File("stats")) == before);
	BOOST_CHECK(!stdfs::exists(stdfs::symlink_status(File("stats.new")))); // the incomplete file is deleted
	BOOST_CHECK_EQUAL(Load(), 5000);

	BOOST_CHECK(Save(7000)); // there is space again
	BOOST_CHECK_EQUAL(Load(), 7000);
}
#endif

BOOST_AUTO_TEST_CASE(MoveFileOverReplacesInOneStep)
{
	const std::string from = File("from").string();
	const std::string to = File("to").string();
	Write(from, "new");
	Write(to, "old");
	BOOST_CHECK(FileSystem::MoveFileOver(from.c_str(), to.c_str()));
	BOOST_CHECK_EQUAL(Content(to), "new");
	BOOST_CHECK(!stdfs::exists(from));

	// without a source nothing happens to the destination
	BOOST_CHECK(!FileSystem::MoveFileOver(from.c_str(), to.c_str()));
	BOOST_CHECK_EQUAL(Content(to), "new");
}

BOOST_AUTO_TEST_SUITE_END()
BOOST_AUTO_TEST_SUITE_END()
