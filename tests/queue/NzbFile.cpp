/*
 *  This file is part of nzbget. See <https://nzbget.com>.
 *
 *  Copyright (C) 2015-2016 Andrey Prygunkov <hugbug@users.sourceforge.net>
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
#include <fstream>
#include "Options.h"
#include "NzbFile.h"
#include "DownloadInfo.h"
#include "FileSystem.h"

BOOST_AUTO_TEST_SUITE(QueueTest)

const fs::path CURR_DIR = fs::current_path();

void TestNzb(std::string testFilename, std::string expectedCategory)
{
	const fs::path nzbFilename = CURR_DIR / "nzbfile" / (testFilename + ".nzb");
	const fs::path infoFilename = CURR_DIR / "nzbfile" / (testFilename + ".txt");

	NzbFile nzbFile(nzbFilename.string().c_str(), "");
	BOOST_REQUIRE(nzbFile.Parse());

	BOOST_CHECK_EQUAL(expectedCategory, nzbFile.GetCategoryFromFile());

	FILE* infofile = fopen(infoFilename.string().c_str(), FOPEN_RB);
	BOOST_REQUIRE(infofile);
	char buffer[1024];

	while (fgets(buffer, sizeof(buffer), infofile) && *buffer == '#') ;
	BOOST_REQUIRE(*buffer);

	int fileCount = atoi(buffer);
	std::unique_ptr<NzbInfo> nzbInfo = nzbFile.DetachNzbInfo();
	BOOST_CHECK_EQUAL(nzbInfo->GetFileCount(), fileCount);
	char lastBuffer[1024];

	for (int i = 0; i < fileCount; i++)
	{
		while (fgets(buffer, sizeof(buffer), infofile) && *buffer == '#') ;
		BOOST_REQUIRE(*buffer);
		FileInfo* fileInfo = nzbInfo->GetFileList()->at(i).get();
		BOOST_REQUIRE(fileInfo);
		Util::TrimRight(buffer);
		BOOST_CHECK_EQUAL(std::string(fileInfo->GetFilename()), std::string(buffer));
		memcpy(lastBuffer, buffer, sizeof(buffer));
	}

	while (fgets(buffer, sizeof(buffer), infofile) && *buffer == '#') ;

	Util::TrimRight(buffer);

	if(strcmp(lastBuffer, buffer) == 0)
	{
		BOOST_CHECK(nzbFile.GetPassword().empty());
	}
	else
	{
		BOOST_CHECK_EQUAL(nzbFile.GetPassword(), std::string(buffer));
	}

	fclose(infofile);

	xmlCleanupParser();
}

BOOST_AUTO_TEST_CASE(NZBParserTest)
{
	TestNzb("dotless", "Movies");
	TestNzb("plain", "TV>4K");
	TestNzb("literal_gt", "TV > 4K");
	TestNzb("passwd{{thisisthepassword}}", "");
	TestNzb("passwdMeta", "");
	TestNzb("passwdEntity", "");
}

BOOST_AUTO_TEST_CASE(SanitizePathSegmentTest)
{
	BOOST_CHECK_EQUAL(FileSystem::SanitizePathSegment("Clean.Release.Name"), "Clean.Release.Name");
	std::string testPath = FileSystem::SanitizePathSegment("../../etc/cron.d");
	BOOST_CHECK(testPath.find('/') == std::string::npos);
	BOOST_CHECK(testPath.find('\\') == std::string::npos);
	BOOST_CHECK(testPath.find("..") == std::string::npos);
	BOOST_CHECK_EQUAL(FileSystem::SanitizePathSegment(".."), "");
	BOOST_CHECK_EQUAL(FileSystem::SanitizePathSegment("."), "");
	BOOST_CHECK_EQUAL(FileSystem::SanitizePathSegment(""), "");
	BOOST_CHECK_EQUAL(FileSystem::SanitizePathSegment("name:with*bad?chars"), "name_with_bad_chars");
	BOOST_CHECK_EQUAL(FileSystem::SanitizePathSegment("folder/sub\\name"), "folder_sub_name");
	BOOST_CHECK_EQUAL(FileSystem::SanitizePathSegment("trailing.dots...   "), "trailing.dots");
	BOOST_CHECK_EQUAL(FileSystem::SanitizePathSegment("   leading.space"), "leading.space");
	BOOST_CHECK_EQUAL(FileSystem::SanitizePathSegment("CON"), "_CON");
	BOOST_CHECK_EQUAL(FileSystem::SanitizePathSegment("NUL.txt"), "_NUL.txt");
	BOOST_CHECK_EQUAL(FileSystem::SanitizePathSegment("AUX"), "_AUX");
	BOOST_CHECK_EQUAL(FileSystem::SanitizePathSegment("COM1"), "_COM1");
	BOOST_CHECK_EQUAL(FileSystem::SanitizePathSegment("PRN.dat"), "_PRN.dat");
	BOOST_CHECK_EQUAL(FileSystem::SanitizePathSegment("LPT1"), "_LPT1");
	BOOST_CHECK_EQUAL(FileSystem::SanitizePathSegment("Vidéo.2026.mkv"), "Vidéo.2026.mkv");
	BOOST_CHECK_EQUAL(FileSystem::SanitizePathSegment("Mädchen.mp4"), "Mädchen.mp4");

	// Consecutive dots and spaces
	BOOST_CHECK_EQUAL(FileSystem::SanitizePathSegment("..."), "");
	BOOST_CHECK_EQUAL(FileSystem::SanitizePathSegment(".. "), "");
	BOOST_CHECK_EQUAL(FileSystem::SanitizePathSegment("prefix..middle...suffix"), "prefix_middle_suffix");
	std::string dotPath1 = FileSystem::SanitizePathSegment(".../");
	BOOST_CHECK(dotPath1.find('/') == std::string::npos);
	BOOST_CHECK(dotPath1.find("..") == std::string::npos);
	std::string dotPath2 = FileSystem::SanitizePathSegment("folder/...");
	BOOST_CHECK(dotPath2.find('/') == std::string::npos);
	BOOST_CHECK(dotPath2.find("..") == std::string::npos);

	// Long dot runs and length bounding
	std::string longDots(10000, '.');
	BOOST_CHECK_EQUAL(FileSystem::SanitizePathSegment(longDots), "");
	std::string longName(2000, 'a');
	BOOST_CHECK_EQUAL(FileSystem::SanitizePathSegment(longName).size(), 239u);

	// UTF-8 boundary truncation: the kept prefix (226 bytes) would end inside "é", so it backs up
	std::string splitUtf8 = std::string(226, 'a') + "\xC3\xA9" + std::string(20, 'z');
	std::string cleanSplit = FileSystem::SanitizePathSegment(splitUtf8);
	BOOST_CHECK_EQUAL(cleanSplit.size(), 239u);
	BOOST_CHECK_EQUAL(cleanSplit.substr(0, 226), std::string(226, 'a'));
	BOOST_CHECK_EQUAL(cleanSplit[226], '-');

	// UTF-8 multi-byte character entirely within the kept prefix is preserved
	std::string intactUtf8 = std::string(224, 'a') + "\xC3\xA9" + std::string(20, 'z');
	std::string cleanIntact = FileSystem::SanitizePathSegment(intactUtf8);
	BOOST_CHECK_EQUAL(cleanIntact.size(), 239u);
	BOOST_CHECK_EQUAL(cleanIntact.substr(224, 2), "\xC3\xA9");

	// Drive and UNC paths
	BOOST_CHECK_EQUAL(FileSystem::SanitizePathSegment("C:\\Windows"), "C__Windows");
	BOOST_CHECK_EQUAL(FileSystem::SanitizePathSegment("\\\\server\\share"), "__server_share");
}

BOOST_AUTO_TEST_CASE(SanitizeRelativePathTest)
{
	std::string sep(1, PATH_SEPARATOR);
	BOOST_CHECK_EQUAL(FileSystem::SanitizeRelativePath("Movies"), "Movies");
	BOOST_CHECK_EQUAL(FileSystem::SanitizeRelativePath("TV/HD"), "TV" + sep + "HD");
	BOOST_CHECK_EQUAL(FileSystem::SanitizeRelativePath("TV / HD"), "TV" + sep + "HD");
	BOOST_CHECK_EQUAL(FileSystem::SanitizeRelativePath("TV>HD"), "TV_HD");
	BOOST_CHECK_EQUAL(FileSystem::SanitizeRelativePath("TV > HD"), "TV _ HD");
	BOOST_CHECK_EQUAL(FileSystem::SanitizeRelativePath("TV\\Shows"), "TV" + sep + "Shows");
	BOOST_CHECK_EQUAL(FileSystem::SanitizeRelativePath("TV/../../HD"), "TV" + sep + "HD");
	BOOST_CHECK_EQUAL(FileSystem::SanitizeRelativePath("TV/./HD"), "TV" + sep + "HD");
	BOOST_CHECK_EQUAL(FileSystem::SanitizeRelativePath("TV/.."), "TV");
	BOOST_CHECK_EQUAL(FileSystem::SanitizeRelativePath("TV/../../../../../etc"), "TV" + sep + "etc");
	BOOST_CHECK_EQUAL(FileSystem::SanitizeRelativePath("../../Movies/4K"), "Movies" + sep + "4K");
	BOOST_CHECK_EQUAL(FileSystem::SanitizeRelativePath("/var/www/"), "var" + sep + "www");
	BOOST_CHECK_EQUAL(FileSystem::SanitizeRelativePath("C:\\Movies\\SciFi"), "C_" + sep + "Movies" + sep + "SciFi");
	BOOST_CHECK_EQUAL(FileSystem::SanitizeRelativePath("Séries/HD"), "Séries" + sep + "HD");
	BOOST_CHECK_EQUAL(FileSystem::SanitizeRelativePath(".."), "");
	BOOST_CHECK_EQUAL(FileSystem::SanitizeRelativePath("../.."), "");
	BOOST_CHECK_EQUAL(FileSystem::SanitizeRelativePath(""), "");

	// Consecutive dots in relative paths
	BOOST_CHECK_EQUAL(FileSystem::SanitizeRelativePath("myfolder/.../file"), "myfolder" + sep + "file");
	BOOST_CHECK_EQUAL(FileSystem::SanitizeRelativePath("myfolder/.. /file"), "myfolder" + sep + "file");
	BOOST_CHECK_EQUAL(FileSystem::SanitizeRelativePath(".../file"), "file");

	// Absolute and UNC path normalization
	BOOST_CHECK_EQUAL(FileSystem::SanitizeRelativePath("\\\\remote-server\\share\\data"), "remote-server" + sep + "share" + sep + "data");
	BOOST_CHECK_EQUAL(FileSystem::SanitizeRelativePath("//remote-server/share/data"), "remote-server" + sep + "share" + sep + "data");
	BOOST_CHECK_EQUAL(FileSystem::SanitizeRelativePath("C:\\Windows\\System32"), "C_" + sep + "Windows" + sep + "System32");
	BOOST_CHECK_EQUAL(FileSystem::SanitizeRelativePath("C:/Windows/System32"), "C_" + sep + "Windows" + sep + "System32");

	// Reserved device names in path components
	BOOST_CHECK_EQUAL(FileSystem::SanitizeRelativePath("LPT1/subfolder"), "_LPT1" + sep + "subfolder");
	BOOST_CHECK_EQUAL(FileSystem::SanitizeRelativePath("movies/CON/item"), "movies" + sep + "_CON" + sep + "item");
}

namespace
{
	void WriteTempNzb(const fs::path& filePath, std::string_view headMeta)
	{
		std::ofstream out(filePath.string());
		out << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
		    << "<!DOCTYPE nzb PUBLIC \"-//newzBin//DTD NZB 1.0//EN\" \"http://www.newzbin.com/DTD/nzb/nzb-1.0.dtd\">\n"
		    << "<nzb xmlns=\"http://www.newzbin.com/DTD/2003/nzb\">\n"
		    << "<head>\n"
		    << headMeta << "\n"
		    << "</head>\n"
		    << "<file poster=\"poster@test.com\" date=\"1335508618\" subject=\"&quot;testfile.mkv&quot; yEnc (1/1)\">\n"
		    << "<groups><group>alt.binaries.test</group></groups>\n"
		    << "<segments><segment bytes=\"100\" number=\"1\">test@msgid</segment></segments>\n"
		    << "</file>\n"
		    << "</nzb>\n";
	}
}

BOOST_AUTO_TEST_CASE(NzbFileMetaParsingTest)
{
	const fs::path tempNzb = fs::temp_directory_path() / "nzbget_test_meta_name.nzb";
	WriteTempNzb(tempNzb,
		"<meta type=\"name\">My.Clean.Release.Name.S01E01 &amp; Special.Edition</meta>\n"
		"<meta type=\"title\">My.Clean.Release.Name.S01E01.mkv</meta>\n"
		"<meta type=\"category\">TV / HD</meta>\n"
		"<meta type=\"password\">secret123</meta>");

	NzbFile nzbFile(tempNzb.string().c_str(), "");
	BOOST_REQUIRE(nzbFile.Parse());

	BOOST_CHECK_EQUAL(nzbFile.GetMetaName(), "My.Clean.Release.Name.S01E01 & Special.Edition");
	BOOST_CHECK_EQUAL(nzbFile.GetMetaTitle(), "My.Clean.Release.Name.S01E01.mkv");
	BOOST_CHECK_EQUAL(nzbFile.GetPassword(), "secret123");
	BOOST_CHECK_EQUAL(nzbFile.GetCategoryFromFile(), "TV / HD");

	auto nzbInfo = nzbFile.DetachNzbInfo();
	BOOST_REQUIRE(nzbInfo);
	BOOST_CHECK_EQUAL(nzbInfo->GetMetaName(), "My.Clean.Release.Name.S01E01 & Special.Edition");

	fs::remove(tempNzb);
}

BOOST_AUTO_TEST_CASE(NzbFileMetaCdataTest)
{
	// libxml2 2.14+ reports CDATA via cdataBlock; NzbFile sets only characters and relies on the parser's fallback
	const fs::path tempNzb = fs::temp_directory_path() / "nzbget_test_meta_cdata.nzb";
	WriteTempNzb(tempNzb,
		"<meta type=\"name\"><![CDATA[Cdata.Name & Raw]]></meta>\n"
		"<meta type=\"title\">Pre <![CDATA[Mid]]> Post</meta>");

	NzbFile nzbFile(tempNzb.string().c_str(), "");
	BOOST_REQUIRE(nzbFile.Parse());

	BOOST_CHECK_EQUAL(nzbFile.GetMetaName(), "Cdata.Name & Raw");
	BOOST_CHECK_EQUAL(nzbFile.GetMetaTitle(), "Pre Mid Post");

	fs::remove(tempNzb);
}

namespace
{
	struct TestFile
	{
		std::string counter;    // end of the subject
		std::vector<int> sizes; // of the listed segments, 0 for a gap
	};

	std::unique_ptr<NzbInfo> ParseFiles(const std::vector<TestFile>& files)
	{
		const fs::path tempNzb = fs::temp_directory_path() / "nzbget_test_unlisted.nzb";
		{
			std::ofstream out(tempNzb.string());
			out << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<nzb xmlns=\"http://www.newzbin.com/DTD/2003/nzb\">\n";
			for (size_t i = 0; i < files.size(); i++)
			{
				out << "<file poster=\"test\" date=\"1335508618\" subject=\"&quot;file" << i << ".rar&quot; yEnc " << files[i].counter
				    << "\">\n<groups><group>alt.binaries.test</group></groups>\n<segments>\n";
				for (size_t k = 0; k < files[i].sizes.size(); k++)
				{
					if (files[i].sizes[k] > 0)
					{
						out << "<segment bytes=\"" << files[i].sizes[k] << "\" number=\"" << k + 1 << "\">" << i << "-" << k << "@test</segment>\n";
					}
				}
				out << "</segments>\n</file>\n";
			}
			out << "</nzb>\n";
		}
		NzbFile nzbFile(tempNzb.string().c_str(), "");
		BOOST_REQUIRE(nzbFile.Parse());
		fs::remove(tempNzb);
		return nzbFile.DetachNzbInfo();
	}
}

BOOST_AUTO_TEST_CASE(NzbFileUnlistedArticlesTest)
{
	const std::vector<int> full(10, 700000);
	std::vector<int> complete = full;
	complete.back() = 300000; // the last part of a file is smaller

	struct Case { const char* name; std::vector<TestFile> files; int total; int missed; };
	const std::vector<Case> cases = {
		{ "complete", { { "(1/10)", complete }, { "(1/10)", complete } }, 20, 0 },
		{ "cut off", { { "(1/100)", full }, { "(1/40)", full } }, 140, 120 },
		{ "one of two is cut off", { { "(1/10)", complete }, { "(1/100)", full } }, 110, 90 },
		{ "sizes differ a little", { { "(1/20)", { 700000, 703000, 698000 } } }, 20, 17 },
		{ "cut off and with a gap", { { "(1/20)", { 700000, 0, 700000 } } }, 20, 18 },
		{ "one part listed", { { "(1/100)", { 700000 } }, { "(1/10)", complete } }, 110, 99 },
		{ "size after the counter", { { "(1/20) 13700000", full } }, 20, 10 },

		// the number of parts is wrong: nothing may be counted as missing
		{ "random number, complete file", { { "(1/5000)", complete } }, 10, 0 },
		{ "one wrong number", { { "(1/5000)", full }, { "(1/77)", complete } }, 20, 0 },
		{ "more parts than in the subject", { { "(1/100)", full }, { "(1/3)", complete } }, 20, 0 },
		{ "small single part", { { "(1/50)", { 20000 } }, { "(1/10)", complete } }, 11, 0 },
		{ "no number", { { "", full }, { "(1)", full }, { "(a/b)", full }, { "(1/100) more text", full } }, 40, 0 },
		{ "nonsense", { { "(0/100)", full }, { "(200/100)", full }, { "(1/99999999999999)", full }, { "(1/-5)", full } }, 40, 0 },
	};

	for (const Case& c : cases)
	{
		std::unique_ptr<NzbInfo> nzbInfo = ParseFiles(c.files);
		BOOST_REQUIRE(nzbInfo);
		BOOST_CHECK_MESSAGE(nzbInfo->GetTotalArticles() == c.total, c.name << ": " << nzbInfo->GetTotalArticles() << " articles");
		BOOST_CHECK_MESSAGE(nzbInfo->GetFailedArticles() == c.missed, c.name << ": " << nzbInfo->GetFailedArticles() << " missed");
		BOOST_CHECK_MESSAGE((nzbInfo->CalcHealth() < 1000) == (c.missed > 0), c.name << ": health " << nzbInfo->CalcHealth());
		for (FileInfo* fileInfo : nzbInfo->GetFileList())
		{
			BOOST_CHECK_EQUAL(fileInfo->GetSize() - fileInfo->GetMissedSize(), fileInfo->GetRemainingSize());
		}
	}

	// 30 of 274 parts, as in a real case: about 11 %
	BOOST_CHECK_EQUAL(ParseFiles({ { "(1/274)", std::vector<int>(30, 700000) } })->CalcHealth(), 109);
}

BOOST_AUTO_TEST_CASE(NzbFileEncodingTest)
{
	// libxml2 is built without iconv: UTF-8 and ISO-8859-1 must still be converted by the parser itself
	struct Case { const char* decl; std::string nameBytes; std::string expectedName; };
	const std::vector<Case> cases = {
		{ "UTF-8", "Caf\xC3\xA9 Name", "Caf\xC3\xA9 Name" },
		{ "ISO-8859-1", "Caf\xE9 Name", "Caf\xC3\xA9 Name" },
		{ "windows-1252", "\x80 Name", "\xE2\x82\xAC Name" },
	};
	for (const Case& c : cases)
	{
		const fs::path tempNzb = fs::temp_directory_path() / "nzbget_test_encoding.nzb";
		{
			std::ofstream out(tempNzb.string(), std::ios::binary);
			out << "<?xml version=\"1.0\" encoding=\"" << c.decl << "\"?>\n"
			    << "<nzb xmlns=\"http://www.newzbin.com/DTD/2003/nzb\">\n"
			    << "<head><meta type=\"name\">" << c.nameBytes << "</meta></head>\n"
			    << "<file poster=\"poster@test.com\" date=\"1335508618\" subject=\"&quot;testfile.mkv&quot; yEnc (1/1)\">\n"
			    << "<groups><group>alt.binaries.test</group></groups>\n"
			    << "<segments><segment bytes=\"100\" number=\"1\">test@msgid</segment></segments>\n"
			    << "</file>\n</nzb>\n";
		}

		NzbFile nzbFile(tempNzb.string().c_str(), "");
		BOOST_REQUIRE_MESSAGE(nzbFile.Parse(), c.decl);
		BOOST_CHECK_EQUAL(nzbFile.GetMetaName(), c.expectedName);

		fs::remove(tempNzb);
	}
}

BOOST_AUTO_TEST_CASE(NzbFileMetaTitleFallbackTest)
{
	const fs::path tempNzb = fs::temp_directory_path() / "nzbget_test_meta_title_fallback.nzb";
	WriteTempNzb(tempNzb, "<meta type=\"title\">Fallback.Release.Title.mkv</meta>");

	NzbFile nzbFile(tempNzb.string().c_str(), "");
	BOOST_REQUIRE(nzbFile.Parse());

	BOOST_CHECK_EQUAL(nzbFile.GetMetaName(), "Fallback.Release.Title.mkv");
	BOOST_CHECK_EQUAL(nzbFile.GetMetaTitle(), "Fallback.Release.Title.mkv");

	auto nzbInfo = nzbFile.DetachNzbInfo();
	BOOST_REQUIRE(nzbInfo);
	BOOST_CHECK_EQUAL(nzbInfo->GetMetaName(), "Fallback.Release.Title.mkv");

	fs::remove(tempNzb);
}

BOOST_AUTO_TEST_CASE(NzbFileMetaPathValidationTest)
{
	const fs::path tempNzb = fs::temp_directory_path() / "nzbget_test_meta_validation.nzb";
	WriteTempNzb(tempNzb,
		"<meta type=\"name\">../../../../test/folder/release</meta>\n"
		"<meta type=\"category\">../../../../media/downloads</meta>");

	NzbFile nzbFile(tempNzb.string().c_str(), "");
	BOOST_REQUIRE(nzbFile.Parse());

	// Slashes and .. in meta name must be normalized and cannot escape base directories
	BOOST_CHECK(nzbFile.GetMetaName().find('/') == std::string::npos);
	BOOST_CHECK(nzbFile.GetMetaName().find('\\') == std::string::npos);
	BOOST_CHECK(nzbFile.GetMetaName().find("..") == std::string::npos);

	// Relative path separators and .. must be safely normalized when generating category path
	std::string sep(1, PATH_SEPARATOR);
	BOOST_CHECK_EQUAL(FileSystem::SanitizeRelativePath(nzbFile.GetCategoryFromFile()), "media" + sep + "downloads");

	fs::remove(tempNzb);
}

BOOST_AUTO_TEST_CASE(NzbFileCategoryControlCharsTest)
{
	const fs::path tempNzb = fs::temp_directory_path() / "nzbget_test_meta_control_chars.nzb";
	WriteTempNzb(tempNzb,
		"<meta type=\"category\">\r\n\t  Movies\r\n/\t4K  \r\n</meta>");

	NzbFile nzbFile(tempNzb.string().c_str(), "");
	BOOST_REQUIRE(nzbFile.Parse());

	// Control characters must be stripped to protect line-based DiskState persistence
	const std::string& category = nzbFile.GetCategoryFromFile();
	BOOST_CHECK(category.find('\n') == std::string::npos);
	BOOST_CHECK(category.find('\r') == std::string::npos);
	BOOST_CHECK(category.find('\t') == std::string::npos);

	std::string sep(1, PATH_SEPARATOR);
	BOOST_CHECK_EQUAL(FileSystem::SanitizeRelativePath(category), "Movies" + sep + "4K");

	fs::remove(tempNzb);
}

BOOST_AUTO_TEST_CASE(EmptyNzbNameFallbackTest)
{
	// MakeNiceNzbName must never return empty string
	BOOST_CHECK_EQUAL(NzbInfo::MakeNiceNzbName("   .nzb", true), "nzb");
	BOOST_CHECK_EQUAL(NzbInfo::MakeNiceNzbName(".nzb", true), "nzb");
	BOOST_CHECK_EQUAL(NzbInfo::MakeNiceNzbName("...", true), "nzb");
	BOOST_CHECK_EQUAL(NzbInfo::MakeNiceNzbName("   ", true), "nzb");
	BOOST_CHECK_EQUAL(NzbInfo::MakeNiceNzbName("", true), "nzb");
	BOOST_CHECK_EQUAL(NzbInfo::MakeNiceNzbName("   .nzb", false), ".nzb");

	// Valid names must not be altered
	BOOST_CHECK_EQUAL(NzbInfo::MakeNiceNzbName("My.Release.nzb", true), "My.Release");
	BOOST_CHECK_EQUAL(NzbInfo::MakeNiceNzbName("My.Release.nzb", false), "My.Release.nzb");
	BOOST_CHECK_EQUAL(NzbInfo::MakeNiceNzbName("My.Release", false), "My.Release");

	// Consecutive dots normalized
	BOOST_CHECK_EQUAL(NzbInfo::MakeNiceNzbName("My..Release...nzb", true), "My_Release");
}

BOOST_AUTO_TEST_CASE(BuildFinalDirNameUniqueIdTest)
{
	NzbInfo nzbInfo1;
	nzbInfo1.SetName("");
	std::string finalDir1 = *nzbInfo1.BuildFinalDirName();
	std::string expectedSuffix1 = "nzb-" + std::to_string(nzbInfo1.GetId());
	BOOST_CHECK(finalDir1.rfind(expectedSuffix1) != std::string::npos);

	NzbInfo nzbInfo2;
	nzbInfo2.SetName("");
	std::string finalDir2 = *nzbInfo2.BuildFinalDirName();
	std::string expectedSuffix2 = "nzb-" + std::to_string(nzbInfo2.GetId());
	BOOST_CHECK(finalDir2.rfind(expectedSuffix2) != std::string::npos);

	// Both empty downloads must have different final directories
	BOOST_CHECK_NE(finalDir1, finalDir2);
}

namespace
{
	// One <file> whose <segments> are the given elements.
	void WriteSegmentsNzb(const fs::path& filePath, std::string_view segments)
	{
		std::ofstream out(filePath.string());
		out << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
		    << "<nzb xmlns=\"http://www.newzbin.com/DTD/2003/nzb\">\n"
		    << "<file poster=\"poster@test.com\" date=\"1335508618\" subject=\"&quot;testfile.mkv&quot; yEnc (1/1)\">\n"
		    << "<groups><group>alt.binaries.test</group></groups>\n"
		    << "<segments>" << segments << "</segments>\n"
		    << "</file>\n"
		    << "</nzb>\n";
	}

	std::string Segment(std::string_view attributes, int id)
	{
		return "<segment " + std::string(attributes) + ">msg" + std::to_string(id) + "@test</segment>\n";
	}

	// parsed is false when the NZB is rejected; the parsed content is returned either way.
	std::unique_ptr<NzbInfo> ParseSegments(std::string_view name, std::string_view segments, bool& parsed)
	{
		const fs::path tempNzb = fs::temp_directory_path() / ("nzbget_test_segments_" + std::string(name) + ".nzb");
		WriteSegmentsNzb(tempNzb, segments);
		NzbFile nzbFile(tempNzb.string().c_str(), "");
		parsed = nzbFile.Parse();
		fs::remove(tempNzb);
		return nzbFile.DetachNzbInfo();
	}

	FileInfo* FirstFile(NzbInfo& nzbInfo)
	{
		return nzbInfo.GetFileList()->at(0).get();
	}

	// One single-segment <file> per subject; an empty one leaves the attribute out.
	std::unique_ptr<NzbInfo> ParseSubjects(const std::vector<std::string>& subjects)
	{
		const fs::path tempNzb = fs::temp_directory_path() / "nzbget_test_subjects.nzb";
		{
			std::ofstream out(tempNzb.string());
			out << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
			    << "<nzb xmlns=\"http://www.newzbin.com/DTD/2003/nzb\">\n";
			int id = 0;
			for (const std::string& subject : subjects)
			{
				out << "<file poster=\"poster@test.com\" date=\"1335508618\"";
				if (!subject.empty()) out << " subject=\"" << *WebUtil::XmlEncode(subject.c_str()) << "\"";
				out << ">\n"
				    << "<groups><group>alt.binaries.test</group></groups>\n"
				    << "<segments><segment bytes=\"100\" number=\"1\">msg" << id++ << "@test</segment></segments>\n"
				    << "</file>\n";
			}
			out << "</nzb>\n";
		}

		NzbFile nzbFile(tempNzb.string().c_str(), "");
		bool parsed = nzbFile.Parse();
		fs::remove(tempNzb);
		BOOST_REQUIRE(parsed);
		return nzbFile.DetachNzbInfo();
	}
}

// An invalid <segment> is skipped with a warning; the NZB still parses and the skipped segment counts as a missed
// article, as any other gap does.

// A number above the limit is refused before the article list grows; its position is unknown, so it adds one missed article.
BOOST_AUTO_TEST_CASE(NzbSegmentNumberAboveLimitSkipped)
{
	bool parsed = false;
	auto nzbInfo = ParseSegments("above_limit",
		Segment("bytes=\"100\" number=\"1\"", 1) + Segment("bytes=\"100\" number=\"262145\"", 2), parsed);
	BOOST_REQUIRE(parsed);
	FileInfo* fileInfo = FirstFile(*nzbInfo);
	BOOST_CHECK_EQUAL(fileInfo->GetArticles()->size(), 1U);
	BOOST_CHECK_EQUAL(fileInfo->GetTotalArticles(), 2);
	BOOST_CHECK_EQUAL(fileInfo->GetMissedArticles(), 1);
}

// A number far past the limit must not grow the article list.
BOOST_AUTO_TEST_CASE(NzbSegmentHugeNumberSkipped)
{
	bool parsed = false;
	auto nzbInfo = ParseSegments("huge_number",
		Segment("bytes=\"100\" number=\"1\"", 1) + Segment("bytes=\"100\" number=\"1000000000\"", 2), parsed);
	BOOST_REQUIRE(parsed);
	FileInfo* fileInfo = FirstFile(*nzbInfo);
	BOOST_CHECK_EQUAL(fileInfo->GetArticles()->size(), 1U);
	BOOST_CHECK_EQUAL(fileInfo->GetTotalArticles(), 2);
	BOOST_CHECK_EQUAL(fileInfo->GetMissedArticles(), 1);
}

// A segment without any attribute is refused like one with a bad attribute, and it is still missed.
BOOST_AUTO_TEST_CASE(NzbSegmentWithoutAttributesCountedAsMissed)
{
	bool parsed = false;
	auto nzbInfo = ParseSegments("no_attributes",
		Segment("bytes=\"100\" number=\"1\"", 1) + "<segment>bare@test</segment>\n", parsed);
	BOOST_REQUIRE(parsed);
	FileInfo* fileInfo = FirstFile(*nzbInfo);
	BOOST_CHECK_EQUAL(fileInfo->GetArticles()->size(), 1U);
	BOOST_CHECK_EQUAL(fileInfo->GetTotalArticles(), 2);
	BOOST_CHECK_EQUAL(fileInfo->GetMissedArticles(), 1);
}

// The number is read up to the first non-digit, as atol did; the trailing text is ignored.
BOOST_AUTO_TEST_CASE(NzbSegmentTrailingTextIgnored)
{
	bool parsed = false;
	auto nzbInfo = ParseSegments("trailing_text",
		Segment("bytes=\"100abc\" number=\"1x\"", 1), parsed);
	BOOST_REQUIRE(parsed);
	FileInfo* fileInfo = FirstFile(*nzbInfo);
	BOOST_REQUIRE_EQUAL(fileInfo->GetArticles()->size(), 1U);
	BOOST_CHECK_EQUAL(fileInfo->GetArticles()->at(0)->GetSize(), 100);
	BOOST_CHECK_EQUAL(fileInfo->GetSize(), int64(100));
}

// A sparse article list is shrunk to the segments it kept, so one high number does not hold a large buffer.
BOOST_AUTO_TEST_CASE(NzbSegmentSparseArticleListReleasesCapacity)
{
	bool parsed = false;
	auto nzbInfo = ParseSegments("sparse_capacity",
		Segment("bytes=\"100\" number=\"262144\"", 1), parsed);
	BOOST_REQUIRE(parsed);
	FileInfo* fileInfo = FirstFile(*nzbInfo);
	BOOST_CHECK_EQUAL(fileInfo->GetArticles()->size(), 1U);
	BOOST_CHECK_EQUAL(fileInfo->GetArticles()->capacity(), 1U);
}

BOOST_AUTO_TEST_CASE(NzbSegmentNumberInvalidSkipped)
{
	const char* numbers[] = {"0", "-1", "x", "99999999999999999999"};
	for (const char* number : numbers)
	{
		bool parsed = false;
		auto nzbInfo = ParseSegments("invalid_number",
			Segment("bytes=\"100\" number=\"1\"", 1) +
			Segment(std::string("bytes=\"100\" number=\"") + number + "\"", 2) +
			Segment("bytes=\"100\" number=\"3\"", 3), parsed);
		BOOST_REQUIRE(parsed);
		FileInfo* fileInfo = FirstFile(*nzbInfo);
		BOOST_CHECK_EQUAL(fileInfo->GetArticles()->size(), 2U);
		BOOST_CHECK_EQUAL(fileInfo->GetTotalArticles(), 3);
		BOOST_CHECK_EQUAL(fileInfo->GetMissedArticles(), 1);
	}
}

BOOST_AUTO_TEST_CASE(NzbSegmentBytesInvalidSkipped)
{
	const char* segmentAttributes[] = {
		"bytes=\"-5\" number=\"2\"",
		"bytes=\"abc\" number=\"2\"",
		"bytes=\"\" number=\"2\"",
		"bytes=\"0\" number=\"2\"",
		"number=\"2\"",
	};
	for (const char* attributes : segmentAttributes)
	{
		bool parsed = false;
		auto nzbInfo = ParseSegments("invalid_bytes",
			Segment("bytes=\"100\" number=\"1\"", 1) + Segment(attributes, 2) +
			Segment("bytes=\"100\" number=\"3\"", 3), parsed);
		BOOST_REQUIRE(parsed);
		FileInfo* fileInfo = FirstFile(*nzbInfo);
		BOOST_CHECK_EQUAL(fileInfo->GetArticles()->size(), 2U);
		BOOST_CHECK_EQUAL(fileInfo->GetTotalArticles(), 3);
		BOOST_CHECK_EQUAL(fileInfo->GetMissedArticles(), 1);
	}
}

// A refused tail segment is missed too; without that the file would finish green with its last article absent.
BOOST_AUTO_TEST_CASE(NzbSegmentBytesAboveMaxSkipped)
{
	bool parsed = false;
	auto nzbInfo = ParseSegments("bytes_above_max",
		Segment("bytes=\"8388608\" number=\"1\"", 1) + Segment("bytes=\"8388609\" number=\"2\"", 2), parsed);
	BOOST_REQUIRE(parsed);
	FileInfo* fileInfo = FirstFile(*nzbInfo);
	BOOST_CHECK_EQUAL(fileInfo->GetArticles()->size(), 1U);
	BOOST_CHECK_EQUAL(fileInfo->GetTotalArticles(), 2);
	BOOST_CHECK_EQUAL(fileInfo->GetMissedArticles(), 1);
	BOOST_CHECK_EQUAL(fileInfo->GetSize(), int64(16777216));
}

// 2^31 and 2^32+1 would wrap to a positive or small int if they were narrowed before the check.
BOOST_AUTO_TEST_CASE(NzbSegmentBytesIntOverflowSkipped)
{
	bool parsed = false;
	auto nzbInfo = ParseSegments("bytes_overflow",
		Segment("bytes=\"100\" number=\"1\"", 1) + Segment("bytes=\"2147483648\" number=\"2\"", 2) +
		Segment("bytes=\"4294967297\" number=\"3\"", 3) + Segment("bytes=\"100\" number=\"4\"", 4), parsed);
	BOOST_REQUIRE(parsed);
	FileInfo* fileInfo = FirstFile(*nzbInfo);
	BOOST_REQUIRE_EQUAL(fileInfo->GetArticles()->size(), 2U);
	BOOST_CHECK_EQUAL(fileInfo->GetArticles()->at(0)->GetSize(), 100);
	BOOST_CHECK_EQUAL(fileInfo->GetArticles()->at(1)->GetSize(), 100);
	BOOST_CHECK_EQUAL(fileInfo->GetTotalArticles(), 4);
	BOOST_CHECK_EQUAL(fileInfo->GetMissedArticles(), 2);
	BOOST_CHECK_EQUAL(fileInfo->GetSize(), int64(400));
}

// The largest accepted number: the article list holds it after the gap compaction.
BOOST_AUTO_TEST_CASE(NzbSegmentNumberAtLimitAccepted)
{
	bool parsed = false;
	auto nzbInfo = ParseSegments("at_limit", Segment("bytes=\"100\" number=\"262144\"", 1), parsed);
	BOOST_REQUIRE(parsed);
	FileInfo* fileInfo = FirstFile(*nzbInfo);
	BOOST_CHECK_EQUAL(fileInfo->GetArticles()->size(), 1U);
	BOOST_CHECK_EQUAL(fileInfo->GetTotalArticles(), 262144);
	BOOST_CHECK_EQUAL(fileInfo->GetMissedArticles(), 262143);
	BOOST_CHECK_EQUAL(fileInfo->GetSize(), int64(262144) * 100);
}

// Gaps keep the existing counts.
BOOST_AUTO_TEST_CASE(NzbSegmentGapsKeepExistingCounts)
{
	bool parsed = false;
	auto middleGaps = ParseSegments("middle_gaps",
		Segment("bytes=\"100\" number=\"1\"", 1) + Segment("bytes=\"100\" number=\"3\"", 3) +
		Segment("bytes=\"100\" number=\"5\"", 5), parsed);
	BOOST_REQUIRE(parsed);
	FileInfo* fileInfo = FirstFile(*middleGaps);
	BOOST_CHECK_EQUAL(fileInfo->GetArticles()->size(), 3U);
	BOOST_CHECK_EQUAL(fileInfo->GetTotalArticles(), 5);
	BOOST_CHECK_EQUAL(fileInfo->GetMissedArticles(), 2);
	BOOST_CHECK_EQUAL(fileInfo->GetMissedSize(), int64(200));
	BOOST_CHECK_EQUAL(fileInfo->GetSize(), int64(500));
	BOOST_CHECK_EQUAL(fileInfo->GetRemainingSize(), int64(300));

	auto leadingGap = ParseSegments("leading_gap",
		Segment("bytes=\"100\" number=\"2\"", 2) + Segment("bytes=\"100\" number=\"3\"", 3), parsed);
	BOOST_REQUIRE(parsed);
	fileInfo = FirstFile(*leadingGap);
	BOOST_CHECK_EQUAL(fileInfo->GetArticles()->size(), 2U);
	BOOST_CHECK_EQUAL(fileInfo->GetTotalArticles(), 3);
	BOOST_CHECK_EQUAL(fileInfo->GetMissedArticles(), 1);
	BOOST_CHECK_EQUAL(fileInfo->GetSize(), int64(300));
}

// Equal names closed by a quote come from the poster: they are kept, the rest of the NZB is not renamed.
BOOST_AUTO_TEST_CASE(NzbFileDuplicateDelimitedNamesAreKept)
{
	auto nzbInfo = ParseSubjects({
		"Show [tag].mp4\" - yEnc (1/1)",
		"Show [tag].mp4\" - yEnc (1/2)",
		"Show [tag].mp4\" - yEnc (1/3)",
		"[4/4] \"Other.mkv\" yEnc (1/1)"});
	BOOST_CHECK(nzbInfo->GetManyDupeFiles());
	BOOST_REQUIRE_EQUAL(nzbInfo->GetFileList()->size(), 4U);
	for (int i = 0; i < 3; ++i)
	{
		BOOST_CHECK_EQUAL(std::string(nzbInfo->GetFileList()->at(i)->GetFilename()), "Show [tag].mp4");
	}
	BOOST_CHECK_EQUAL(std::string(nzbInfo->GetFileList()->at(3)->GetFilename()), "Other.mkv");
}

// Equal names guessed from unquoted subjects mean the guess was wrong: the subjects are used instead.
BOOST_AUTO_TEST_CASE(NzbFileDuplicateGuessedNamesFallBackToSubjects)
{
	auto nzbInfo = ParseSubjects({
		"Show - Episode One - Final Cut.mkv yEnc",
		"Show - Episode Two - Final Cut.mkv yEnc",
		"Show - Episode Three - Final Cut.mkv yEnc"});
	BOOST_CHECK(nzbInfo->GetManyDupeFiles());
	BOOST_REQUIRE_EQUAL(nzbInfo->GetFileList()->size(), 3U);
	BOOST_CHECK_EQUAL(std::string(nzbInfo->GetFileList()->at(0)->GetFilename()), "Show - Episode One - Final Cut.mkv yEnc");
	BOOST_CHECK_EQUAL(std::string(nzbInfo->GetFileList()->at(1)->GetFilename()), "Show - Episode Two - Final Cut.mkv yEnc");
}

// Without a subject a file is named after the nzb-file; if that makes names collide, after its internal id.
BOOST_AUTO_TEST_CASE(NzbFileWithoutSubject)
{
	auto single = ParseSubjects({""});
	BOOST_CHECK(std::string(FirstFile(*single)->GetFilename()).ends_with("nzbget_test_subjects.nzb"));

	auto several = ParseSubjects({"", "", ""});
	BOOST_CHECK(!several->GetManyDupeFiles());
	for (const auto& fileInfo : *several->GetFileList())
	{
		BOOST_CHECK_EQUAL(std::string(fileInfo->GetFilename()), std::to_string(fileInfo->GetId()));
	}
}

// Pins the hashes so that unintended changes to parsing or hashing show up. The hashes are computed from the parsed
// filenames, so a change in parsing changes them and the duplicate detection of stored entries stops matching.
BOOST_AUTO_TEST_CASE(NzbFileContentHashesAreStable)
{
	struct OptionsOverride
	{
		Options* previous = g_Options;
		Options::CmdOptList cmdOpts{"SevenZipCmd=7z", "UnrarCmd=unrar", "ParIgnoreExt=.sfv, .nzb, .nfo"};
		std::unique_ptr<Options> options = std::make_unique<Options>(&cmdOpts, nullptr);
		~OptionsOverride() { options.reset(); g_Options = previous; }
	} optionsOverride;
	g_Options = optionsOverride.options.get();

	struct Case { const char* name; std::vector<std::string> subjects; uint32 full; uint32 filtered; };
	const Case cases[] = {
		{"lone_quote", {
			"[1/6] \"Zeta.mkv\" yEnc (1/1)",
			"[2/6] \"Info.nfo\" yEnc (1/1)",
			"Show [tag].mp4\" - yEnc (1/2)",
			"Show [tag].mp4\" - yEnc (1/3)",
			"Show [tag].mp4\" - yEnc (1/4)",
			"Show [tag].nfo\" - yEnc (1/1)",
			"Show [tag].par2\" - yEnc (1/1)"}, 1886780789u, 2636239846u},
		{"quoted_duplicates", {
			"\"same.bin\" yEnc (1/1)",
			"\"same.bin\" yEnc (1/2)",
			"\"same.bin\" yEnc (1/3)",
			"\"aaa.bin\" yEnc (1/1)",
			"\"zzz.nfo\" yEnc (1/1)"}, 4127847915u, 1888396499u},
		{"equal_names", {
			"[1/8] \"a.rar\"", "[2/8] \"b.rar\"", "[3/8] \"c.rar\"", "[4/8] \"d.rar\"",
			"[5/8] \"d.rar\"", "[6/8] \"c.rar\"", "[7/8] \"b.rar\"", "[8/8] \"a.rar\""}, 2293424664u, 2293424664u},
		{"unquoted", {
			"Show - Episode One - Final Cut.mkv yEnc (1/1)",
			"Singer - [04/25] - Sweetest Somebody (I Know).flac",
			"Bla [Now it's done.exe]",
			"Subject [02/30] - \"\"Part.nzb\"\" yEnc",
			"[PRiVATE]-[WtFnZb]-[24]-[filename] - \"\" yEnc (2/12345)"}, 1057551050u, 3627951079u},
	};

	for (const Case& c : cases)
	{
		auto nzbInfo = ParseSubjects(c.subjects);
		BOOST_CHECK_MESSAGE(nzbInfo->GetFullContentHash() == c.full,
			c.name << " full " << nzbInfo->GetFullContentHash() << "u");
		BOOST_CHECK_MESSAGE(nzbInfo->GetFilteredContentHash() == c.filtered,
			c.name << " filtered " << nzbInfo->GetFilteredContentHash() << "u");
	}
}

BOOST_AUTO_TEST_SUITE_END()
