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

#include "DirectRenamer.h"
#include "Options.h"
#include "TestSupport.h"
#include <boost/test/unit_test.hpp>
#include <fstream>

// Test seam: the renaming rules are private; DirectRenamer befriends this class.
class DirectRenamerTest : public DirectRenamer
{
public:
	explicit DirectRenamerTest(disk::OpenFiles& openFiles) : DirectRenamer(openFiles) {}

	int RenameCompletedFilesFor(NzbInfo* nzbInfo, FileHashList* parHashes)
	{
		int vol = 1;
		return RenameCompletedFiles(nzbInfo, parHashes, false, vol);
	}

protected:
	void RenameCompleted(DownloadQueue* downloadQueue, NzbInfo* nzbInfo) override {}
	void PauseChanged(DownloadQueue* downloadQueue) override {}
};

BOOST_AUTO_TEST_SUITE(DirectRenamerSuite)

static void WriteTestFile(const fs::path& path, const std::string& content) { std::ofstream(path) << content; }

static std::string ReadTestFile(const fs::path& path)
{
	std::ifstream in(path);
	return std::string(std::istreambuf_iterator<char>(in), {});
}

BOOST_AUTO_TEST_CASE(RenameCompletedFilesKeepsExistingTarget)
{
	const fs::path baseDir = fs::current_path() / "DirectRenamerKeepsExistingTarget";
	const fs::path destDir = baseDir / "dest";
	fs::remove_all(baseDir);
	fs::create_directories(destDir);

	const std::string interDirOpt = "InterDir=" + (baseDir / "inter").string();
	const std::string destDirOpt = "DestDir=" + (baseDir / "final").string();
	Options::CmdOptList cmdOpts;
	cmdOpts.push_back(interDirOpt.c_str());
	cmdOpts.push_back(destDirOpt.c_str());
	cmdOpts.push_back("HardLinking=yes");
	OptionsGuard optionsGuard;
	Options options(&cmdOpts, nullptr);

	WriteTestFile(destDir / "a.dat", "old");
	WriteTestFile(destDir / "b.mkv", "other");

	NzbInfo nzbInfo;
	nzbInfo.SetDestDir(destDir.string().c_str());
	nzbInfo.GetCompletedFiles()->emplace_back(1, "a.dat", "", CompletedFile::cfSuccess, 0, false, "hash", "");
	DirectRenamer::FileHashList parHashes;
	parHashes.emplace_back("b.mkv", "hash");

	const fs::path finalNzbDir = *nzbInfo.BuildFinalDirName();
	disk::OpenFiles openFiles;
	DirectRenamerTest renamer(openFiles);
	int renamed = renamer.RenameCompletedFilesFor(&nzbInfo, &parHashes);

	BOOST_CHECK_EQUAL(renamed, 0);
	BOOST_CHECK_EQUAL(ReadTestFile(destDir / "b.mkv"), "other");
	BOOST_CHECK_EQUAL(ReadTestFile(destDir / "a.dat"), "old");
	BOOST_CHECK(!fs::exists(finalNzbDir / "b.mkv"));

	fs::remove_all(baseDir);
}

BOOST_AUTO_TEST_CASE(RenameCompletedFilesHardlinksIntoSubdirectory)
{
	const fs::path baseDir = fs::current_path() / "DirectRenamerHardlinkSubdir";
	const fs::path interDir = baseDir / "inter";
	const fs::path finalDir = baseDir / "final";
	const fs::path destDir = interDir / "nzb";
	fs::remove_all(baseDir);
	fs::create_directories(destDir);

	const std::string interDirOpt = "InterDir=" + interDir.string();
	const std::string destDirOpt = "DestDir=" + finalDir.string();
	Options::CmdOptList cmdOpts;
	cmdOpts.push_back(interDirOpt.c_str());
	cmdOpts.push_back(destDirOpt.c_str());
	cmdOpts.push_back("HardLinking=yes");
	OptionsGuard optionsGuard;
	Options options(&cmdOpts, nullptr);

	WriteTestFile(destDir / "a.dat", "data");

	NzbInfo nzbInfo;
	nzbInfo.SetDestDir(destDir.string().c_str());
	nzbInfo.GetCompletedFiles()->emplace_back(1, "a.dat", "", CompletedFile::cfSuccess, 0, false, "hash", "");
	DirectRenamer::FileHashList parHashes;
	parHashes.emplace_back("sub/b.mkv", "hash");

	const fs::path finalNzbDir = *nzbInfo.BuildFinalDirName();
	disk::OpenFiles openFiles;
	DirectRenamerTest renamer(openFiles);
	int renamed = renamer.RenameCompletedFilesFor(&nzbInfo, &parHashes);

	BOOST_CHECK_EQUAL(renamed, 1);
	BOOST_CHECK_EQUAL(ReadTestFile(destDir / "sub" / "b.mkv"), "data");
	BOOST_CHECK_EQUAL(ReadTestFile(finalNzbDir / "sub" / "b.mkv"), "data");

	fs::remove_all(baseDir);
}

BOOST_AUTO_TEST_CASE(RenameCompletedFilesWithoutInterDirDoesNotHardlink)
{
	const fs::path baseDir = fs::current_path() / "DirectRenamerNoInterDir";
	const fs::path destDir = baseDir / "dest";
	fs::remove_all(baseDir);
	fs::create_directories(destDir);

	const std::string destDirOpt = "DestDir=" + destDir.string();
	Options::CmdOptList cmdOpts;
	cmdOpts.push_back(destDirOpt.c_str());
	cmdOpts.push_back("HardLinking=yes");
	OptionsGuard optionsGuard;
	Options options(&cmdOpts, nullptr);

	WriteTestFile(destDir / "a.dat", "data");

	NzbInfo nzbInfo;
	nzbInfo.SetDestDir(destDir.string().c_str());
	nzbInfo.GetCompletedFiles()->emplace_back(1, "a.dat", "", CompletedFile::cfSuccess, 0, false, "hash", "");
	DirectRenamer::FileHashList parHashes;
	parHashes.emplace_back("b.mkv", "hash");

	disk::OpenFiles openFiles;
	DirectRenamerTest renamer(openFiles);
	int renamed = renamer.RenameCompletedFilesFor(&nzbInfo, &parHashes);

	BOOST_CHECK_EQUAL(renamed, 1);
	BOOST_CHECK_EQUAL(ReadTestFile(destDir / "b.mkv"), "data");
	BOOST_CHECK(!fs::exists(destDir / "a.dat"));
	BOOST_CHECK(nzbInfo.GetHardLinkPath().empty());

	fs::remove_all(baseDir);
}

BOOST_AUTO_TEST_CASE(RenameCompletedFilesDoesNotOverwriteSharedTarget)
{
	const fs::path baseDir = fs::current_path() / "DirectRenamerSharedTarget";
	const fs::path destDir = baseDir / "dest";
	fs::remove_all(baseDir);
	fs::create_directories(destDir);

	const std::string destDirOpt = "DestDir=" + destDir.string();
	Options::CmdOptList cmdOpts;
	cmdOpts.push_back(destDirOpt.c_str());
	OptionsGuard optionsGuard;
	Options options(&cmdOpts, nullptr);

	WriteTestFile(destDir / "a.dat", "first");
	WriteTestFile(destDir / "c.dat", "second");

	NzbInfo nzbInfo;
	nzbInfo.SetDestDir(destDir.string().c_str());
	nzbInfo.GetCompletedFiles()->emplace_back(1, "a.dat", "", CompletedFile::cfSuccess, 0, false, "hash", "");
	nzbInfo.GetCompletedFiles()->emplace_back(2, "c.dat", "", CompletedFile::cfSuccess, 0, false, "hash", "");
	DirectRenamer::FileHashList parHashes;
	parHashes.emplace_back("b.mkv", "hash");

	disk::OpenFiles openFiles;
	DirectRenamerTest renamer(openFiles);
	int renamed = renamer.RenameCompletedFilesFor(&nzbInfo, &parHashes);

	BOOST_CHECK_EQUAL(renamed, 1);
	BOOST_CHECK_EQUAL(ReadTestFile(destDir / "b.mkv"), "first");
	BOOST_CHECK_EQUAL(ReadTestFile(destDir / "c.dat"), "second");

	fs::remove_all(baseDir);
}

BOOST_AUTO_TEST_SUITE_END()
