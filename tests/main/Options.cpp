/*
 *  This file is part of nzbget. See <https://nzbget.com>.
 *
 *  Copyright (C) 2015-2016 Andrey Prygunkov <hugbug@users.sourceforge.net>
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

#include "boost/test/unit_test.hpp"
#include <algorithm>
#include <fstream>
#include <iterator>
#include <string_view>
#include <iostream>
#include <numeric>
#include <regex>
#include <string>
#include <vector>
#include "Options.h"
#include "FeedInfo.h"
#include "FileSystem.h"
#include "ThreadPlan.h"

std::ostream& operator<<(std::ostream& os, FeedInfo::CategorySource categorySource)
{
	return os << static_cast<int>(categorySource);
}

BOOST_AUTO_TEST_SUITE(MainTest)

class OptionsExtenderMock : public Options::Extender
{
public:
	int m_newsServers;
	int m_feeds;
	int m_tasks;
	std::vector<FeedInfo::CategorySource> m_categorySources;
	std::vector<unsigned int> m_certVerifLevels;
	std::vector<int> m_serverQuotas;
	std::vector<int> m_pipelineModes;

	OptionsExtenderMock() : m_newsServers(0), m_feeds(0), m_tasks(0) {}

protected:
	void AddNewsServer(int id, bool active, const char* name, const char* host, int port, int ipVersion,
					   int pipelineMode, const char* user, const char* pass, bool joinGroup, bool tls,
					   const char* cipher, int maxConnections, int retention, int level, int group, bool optional,
					   unsigned int certVerificationfLevel, int quota = 0) override
	{
		m_newsServers++;
		m_pipelineModes.push_back(pipelineMode);
		m_serverQuotas.push_back(quota);
	}

	void AddFeed(
		int id, 
		const char* name, 
		const char* url, 
		int interval,
		const char* filter, 
		bool backlog, 
		bool pauseNzb, 
		const char* category,
		FeedInfo::CategorySource categorySource, 
		int priority, 
		const char* feedScript,
		unsigned int certVerifLevel
	) override
	{
		m_feeds++;
		m_categorySources.push_back(categorySource);
		m_certVerifLevels.push_back(certVerifLevel);
	}

	void AddTask(int id, int hours, int minutes, int weekDaysBits, Options::ESchedulerCommand command, const char* param) override
	{
		m_tasks++;
	}

	void SetupFirstStart(const char*) override
	{
	}
};

BOOST_AUTO_TEST_CASE(OptionsInitWithoutConfigurationFileTest)
{
	Options options(nullptr, nullptr);

	BOOST_CHECK(options.GetConfigFilename() == nullptr);
#ifdef WIN32
	BOOST_CHECK(strcmp(options.GetTempDir(), "nzbget/tmp") == 0);
#else
	BOOST_CHECK(strcmp(options.GetTempDir(), "~/downloads/tmp") == 0);
#endif
}

BOOST_AUTO_TEST_CASE(PassingCommandLineOptions)
{
	Options::CmdOptList cmdOpts;
	cmdOpts.push_back("ControlUsername=my-user-name-1");
	cmdOpts.push_back("ControlUsername=my-user-name-2");

	Options options(&cmdOpts, nullptr);

	BOOST_TEST(options.GetConfigFilename() == nullptr);
	BOOST_TEST(strcmp(options.GetControlUsername(), "my-user-name-2") == 0);
}

// Very old configuration files have them. The message about it names other options and must not crash.
BOOST_AUTO_TEST_CASE(ObsoleteScriptOptionsAreIgnored)
{
	for (const char* option : { "PostProcess=old.sh", "NZBProcess=old.sh", "NZBAddedProcess=old.sh", "RetryOnCrcError=yes" })
	{
		Options::CmdOptList cmdOpts;
		cmdOpts.push_back(option);
		BOOST_CHECK_NO_THROW(Options(&cmdOpts, nullptr));
	}
}

BOOST_AUTO_TEST_CASE(ServerModeIsParsedPerServerAndDefaultsToAuto)
{
	Options::CmdOptList cmdOpts;
	cmdOpts.push_back("Server1.Host=news.mynewsserver.com");
	cmdOpts.push_back("Server1.Port=119");
	cmdOpts.push_back("Server1.Connections=4");
	cmdOpts.push_back("Server1.Mode=Sequential");

	cmdOpts.push_back("Server2.Host=news1.mynewsserver.com");
	cmdOpts.push_back("Server2.Port=563");
	cmdOpts.push_back("Server2.Connections=2");
	cmdOpts.push_back("Server2.Mode=pipelined");

	cmdOpts.push_back("Server3.Host=news2.mynewsserver.com");
	cmdOpts.push_back("Server3.Port=119");
	cmdOpts.push_back("Server3.Connections=2");

	OptionsExtenderMock extender;
	Options options(&cmdOpts, &extender);

	BOOST_REQUIRE_EQUAL(extender.m_pipelineModes.size(), 3U);
	BOOST_CHECK_EQUAL(extender.m_pipelineModes[0], 2); // sequential
	BOOST_CHECK_EQUAL(extender.m_pipelineModes[1], 1); // pipelined
	BOOST_CHECK_EQUAL(extender.m_pipelineModes[2], 0); // auto
}

BOOST_AUTO_TEST_CASE(CallingExtender)
{
	Options::CmdOptList cmdOpts;
	cmdOpts.push_back("Server1.Host=news.mynewsserver.com");
	cmdOpts.push_back("Server1.Port=119");
	cmdOpts.push_back("Server1.Connections=4");

	cmdOpts.push_back("Server2.Host=news1.mynewsserver.com");
	cmdOpts.push_back("Server2.Port=563");
	cmdOpts.push_back("Server2.Connections=2");

	cmdOpts.push_back("Feed1.Url=http://my.feed.com");

	cmdOpts.push_back("Task1.Time=*:00");
	cmdOpts.push_back("Task1.WeekDays=1-7");
	cmdOpts.push_back("Task1.Command=pausedownload");

	OptionsExtenderMock extender;
	Options options(&cmdOpts, &extender);

	BOOST_CHECK_EQUAL(extender.m_newsServers, 2);
	BOOST_CHECK_EQUAL(extender.m_feeds, 1);
	BOOST_CHECK_EQUAL(extender.m_tasks, 24);
	BOOST_CHECK_EQUAL(extender.m_categorySources[0], FeedInfo::CategorySource::NZBFile);
}

BOOST_AUTO_TEST_CASE(ParseCategorySourceTest)
{
	Options::CmdOptList cmdOpts;

	cmdOpts.push_back("Feed1.Url=http://my.feed.com");
	cmdOpts.push_back("Feed1.CategorySource=Auto");

	cmdOpts.push_back("Feed2.Url=http://my.feed2.com");
	cmdOpts.push_back("Feed2.CategorySource=NZBFile");

	cmdOpts.push_back("Feed3.Url=http://my.feed3.com");
	cmdOpts.push_back("Feed3.CategorySource=FeedFile");

	cmdOpts.push_back("Feed4.Url=http://my.feed4.com");
	cmdOpts.push_back("Feed4.CategorySource=auto");

	cmdOpts.push_back("Feed5.Url=http://my.feed5.com");
	cmdOpts.push_back("Feed5.CategorySource=nzbfile");

	cmdOpts.push_back("Feed6.Url=http://my.feed6.com");
	cmdOpts.push_back("Feed6.CategorySource=feedfile");

	cmdOpts.push_back("Feed7.Url=http://my.feed7.com");
	cmdOpts.push_back("Feed7.CategorySource=auto and nzbfile and feedfile");

	OptionsExtenderMock extender;
	Options options(&cmdOpts, &extender);

	BOOST_CHECK_EQUAL(extender.m_categorySources[0], FeedInfo::CategorySource::Auto);
	BOOST_CHECK_EQUAL(extender.m_categorySources[1], FeedInfo::CategorySource::NZBFile);
	BOOST_CHECK_EQUAL(extender.m_categorySources[2], FeedInfo::CategorySource::FeedFile);
	BOOST_CHECK_EQUAL(extender.m_categorySources[3], FeedInfo::CategorySource::Auto);
	BOOST_CHECK_EQUAL(extender.m_categorySources[4], FeedInfo::CategorySource::NZBFile);
	BOOST_CHECK_EQUAL(extender.m_categorySources[5], FeedInfo::CategorySource::FeedFile);
	BOOST_CHECK_EQUAL(extender.m_categorySources[6], FeedInfo::CategorySource::Auto);
}

BOOST_AUTO_TEST_CASE(ParsePathsTest)
{
	Options::CmdOptList cmdOpts;

	cmdOpts.push_back("MainDir=/usr/etc/nzbget");
	cmdOpts.push_back("DestDir=/usr/etc/nzbget/dst");
	cmdOpts.push_back("InterDir=/usr/etc/nzbget/inter");
	cmdOpts.push_back("TempDir=/usr/etc/nzbget/tmp");
	cmdOpts.push_back("WebDir=/usr/etc/nzbget/webui");
	cmdOpts.push_back("NzbDir=/usr/etc/nzbget/nzb");
	cmdOpts.push_back("QueueDir=/usr/etc/nzbget/queue");
	cmdOpts.push_back("LockFile=/usr/etc/nzbget/nzbget.lock");
	cmdOpts.push_back("LogFile=/usr/etc/nzbget/nzbget.log");
	cmdOpts.push_back("ConfigTemplate=/usr/etc/nzbget/nzbget.template.conf");
	cmdOpts.push_back("CertStore=/usr/etc/nzbget/cacert.pem");
	cmdOpts.push_back("SecureCert=/usr/etc/nzbget/cert.pem");
	cmdOpts.push_back("SecureKey=/usr/etc/nzbget/key.pem");
	cmdOpts.push_back("UnpackPassFile=/usr/etc/nzbget/unpackpass");
	cmdOpts.push_back("ScriptDir=/usr/etc/nzbget/scripts;/usr/etc/nzbget/scripts2;");

	OptionsExtenderMock extender;
	Options options(&cmdOpts, &extender);

	BOOST_CHECK_EQUAL(options.GetMainDir(), "/usr/etc/nzbget");
	BOOST_CHECK_EQUAL(options.GetDestDir(), "/usr/etc/nzbget/dst");
	BOOST_CHECK_EQUAL(options.GetInterDir(), "/usr/etc/nzbget/inter");
	BOOST_CHECK_EQUAL(options.GetTempDir(), "/usr/etc/nzbget/tmp");
	BOOST_CHECK_EQUAL(options.GetWebDir(), "/usr/etc/nzbget/webui");
	BOOST_CHECK_EQUAL(options.GetNzbDir(), "/usr/etc/nzbget/nzb");
	BOOST_CHECK_EQUAL(options.GetQueueDir(), "/usr/etc/nzbget/queue");
	BOOST_CHECK_EQUAL(options.GetLockFile(), "/usr/etc/nzbget/nzbget.lock");
	BOOST_CHECK_EQUAL(options.GetLogFile(), "/usr/etc/nzbget/nzbget.log");
	BOOST_CHECK_EQUAL(options.GetConfigTemplate(), "/usr/etc/nzbget/nzbget.template.conf");
	BOOST_CHECK_EQUAL(options.GetCertStore(), "/usr/etc/nzbget/cacert.pem");
	BOOST_CHECK_EQUAL(options.GetSecureCert(), "/usr/etc/nzbget/cert.pem");
	BOOST_CHECK_EQUAL(options.GetSecureKey(), "/usr/etc/nzbget/key.pem");
	BOOST_CHECK_EQUAL(options.GetUnpackPassFilePath(), "/usr/etc/nzbget/unpackpass");

	const std::vector<fs::path>& scriptPaths = options.GetScriptDirPaths();

	BOOST_REQUIRE_EQUAL(scriptPaths.size(), 2);
	BOOST_CHECK_EQUAL(scriptPaths[0], "/usr/etc/nzbget/scripts");
	BOOST_CHECK_EQUAL(scriptPaths[1], "/usr/etc/nzbget/scripts2");
}

BOOST_AUTO_TEST_CASE(ParseToolPathsTest)
{
	{
		Options::CmdOptList cmdOpts;
		cmdOpts.push_back("UnrarCmd=/test/path/unrar");
		cmdOpts.push_back("SevenZipCmd=/test/path/7z");

		OptionsExtenderMock extender;
		Options options(&cmdOpts, &extender);

		BOOST_CHECK_EQUAL(options.GetUnrarPath(), "/test/path/unrar");
		BOOST_CHECK_EQUAL(options.GetSevenZipPath(), "/test/path/7z");
	}

	{
		Options::CmdOptList cmdOpts;
		cmdOpts.push_back("UnrarCmd='C:\\Test Path\\unrar.exe' -y");
		cmdOpts.push_back("SevenZipCmd='C:\\Test Path\\7z.exe' -y");

		OptionsExtenderMock extender;
		Options options(&cmdOpts, &extender);

		BOOST_CHECK_EQUAL(options.GetUnrarPath(), "C:\\Test Path\\unrar.exe");
		BOOST_CHECK_EQUAL(options.GetSevenZipPath(), "C:\\Test Path\\7z.exe");
	}
}

BOOST_AUTO_TEST_CASE(ParseFeedCertVerificationTest)
{
	Options::CmdOptList cmdOpts;

	cmdOpts.push_back("Feed1.Url=http://my.feed.com");
	cmdOpts.push_back("Feed1.CertVerification=None");

	cmdOpts.push_back("Feed2.Url=http://my.feed2.com");
	cmdOpts.push_back("Feed2.CertVerification=Minimal");

	cmdOpts.push_back("Feed3.Url=http://my.feed3.com");
	cmdOpts.push_back("Feed3.CertVerification=Strict");

	cmdOpts.push_back("Feed4.Url=http://my.feed4.com");
	cmdOpts.push_back("Feed4.CertVerification=none");

	cmdOpts.push_back("Feed5.Url=http://my.feed5.com");

	OptionsExtenderMock extender;
	Options options(&cmdOpts, &extender);

	BOOST_CHECK_EQUAL(extender.m_certVerifLevels.size(), 5);
	BOOST_CHECK_EQUAL(extender.m_certVerifLevels[0], Options::ECertVerifLevel::cvNone);
	BOOST_CHECK_EQUAL(extender.m_certVerifLevels[1], Options::ECertVerifLevel::cvMinimal);
	BOOST_CHECK_EQUAL(extender.m_certVerifLevels[2], Options::ECertVerifLevel::cvStrict);
	BOOST_CHECK_EQUAL(extender.m_certVerifLevels[3], Options::ECertVerifLevel::cvNone);
	BOOST_CHECK_EQUAL(extender.m_certVerifLevels[4], Options::ECertVerifLevel::cvStrict);
}

BOOST_AUTO_TEST_CASE(PathOptionsAreTrimmed)
{
	Options::CmdOptList cmdOpts;
	cmdOpts.push_back("MainDir= /nzbget-test/main ");
	cmdOpts.push_back("DestDir=\t/nzbget-test/dst  ");
	cmdOpts.push_back("InterDir= /nzbget-test/inter ");
	cmdOpts.push_back("TempDir= /nzbget-test/tmp ");
	cmdOpts.push_back("QueueDir= /nzbget-test/queue ");
	cmdOpts.push_back("WebDir= /nzbget-test/web ");
	cmdOpts.push_back("NzbDir= /nzbget-test/nzb ");
	cmdOpts.push_back("ScriptDir= /nzbget-test/scripts ");
	cmdOpts.push_back("ConfigTemplate= /nzbget-test/nzbget.conf.template ");
	cmdOpts.push_back("SecureCert= /nzbget-test/cert.pem ");
	cmdOpts.push_back("SecureKey= /nzbget-test/key.pem ");
	cmdOpts.push_back("CertStore= /nzbget-test/cacert.pem ");
	cmdOpts.push_back("LockFile= /nzbget-test/nzbget.lock ");
	cmdOpts.push_back("LogFile= /nzbget-test/nzbget.log ");
	cmdOpts.push_back("UnpackPassFile= /nzbget-test/passwords.txt ");
	cmdOpts.push_back("Category1.Name=movies");
	cmdOpts.push_back("Category1.DestDir= /nzbget-test/movies ");
	cmdOpts.push_back("ControlPassword= secret ");

	Options options(&cmdOpts, nullptr);

	BOOST_CHECK_EQUAL(std::string(options.GetMainDir()), "/nzbget-test/main");
	BOOST_CHECK_EQUAL(std::string(options.GetDestDir()), "/nzbget-test/dst");
	BOOST_CHECK_EQUAL(std::string(options.GetInterDir()), "/nzbget-test/inter");
	BOOST_CHECK_EQUAL(std::string(options.GetTempDir()), "/nzbget-test/tmp");
	BOOST_CHECK_EQUAL(std::string(options.GetQueueDir()), "/nzbget-test/queue");
	BOOST_CHECK_EQUAL(std::string(options.GetWebDir()), "/nzbget-test/web");
	BOOST_CHECK_EQUAL(std::string(options.GetNzbDir()), "/nzbget-test/nzb");
	BOOST_CHECK_EQUAL(std::string(options.GetScriptDir()), "/nzbget-test/scripts");
	BOOST_CHECK_EQUAL(std::string(options.GetConfigTemplate()), "/nzbget-test/nzbget.conf.template");
	BOOST_CHECK_EQUAL(std::string(options.GetSecureCert()), "/nzbget-test/cert.pem");
	BOOST_CHECK_EQUAL(std::string(options.GetSecureKey()), "/nzbget-test/key.pem");
	BOOST_CHECK_EQUAL(std::string(options.GetCertStore()), "/nzbget-test/cacert.pem");
	BOOST_CHECK_EQUAL(std::string(options.GetLockFile()), "/nzbget-test/nzbget.lock");
	BOOST_CHECK_EQUAL(std::string(options.GetLogFile()), "/nzbget-test/nzbget.log");
	BOOST_CHECK_EQUAL(std::string(options.GetUnpackPassFile()), "/nzbget-test/passwords.txt");
	BOOST_CHECK_EQUAL(options.GetCategories()->at(0).GetDestDir(), std::string("/nzbget-test/movies"));

	// not a path: blanks are part of the value
	BOOST_CHECK_EQUAL(std::string(options.GetControlPassword()), " secret ");
}

BOOST_AUTO_TEST_CASE(BlankPathOptionIsSameAsEmpty)
{
	Options::CmdOptList blankCmd;
	blankCmd.push_back("InterDir=   ");
	Options blank(&blankCmd, nullptr);

	Options::CmdOptList emptyCmd;
	emptyCmd.push_back("InterDir=");
	Options empty(&emptyCmd, nullptr);

	BOOST_CHECK_EQUAL(std::string(blank.GetInterDir()), std::string(empty.GetInterDir()));
}

#ifndef WIN32
BOOST_AUTO_TEST_CASE(TildePathOptionIsExpandedAfterTrimming)
{
	Options::CmdOptList cmdOpts;
	cmdOpts.push_back("MainDir= ~/nzbget-test ");
	Options options("nzbget", nullptr, true, &cmdOpts, nullptr);

	BOOST_CHECK_EQUAL(std::string(options.GetMainDir()), std::string(FileSystem::ExpandHomePath("~/nzbget-test")));
	BOOST_CHECK(!std::string(options.GetMainDir()).starts_with("~"));
}
#endif

BOOST_AUTO_TEST_CASE(IsPathOptionMatchesPathOptionsOnly)
{
	BOOST_CHECK(Options::IsPathOption("MainDir"));
	BOOST_CHECK(Options::IsPathOption("maindir"));
	BOOST_CHECK(Options::IsPathOption("UnpackPassFile"));
	BOOST_CHECK(Options::IsPathOption("Category1.DestDir"));
	BOOST_CHECK(Options::IsPathOption("category12.destdir"));

	BOOST_CHECK(!Options::IsPathOption(""));
	BOOST_CHECK(!Options::IsPathOption("ControlPassword"));
	BOOST_CHECK(!Options::IsPathOption("Server1.DestDir"));
	BOOST_CHECK(!Options::IsPathOption("Category1.Name"));
	BOOST_CHECK(!Options::IsPathOption("Category.DestDir"));
	BOOST_CHECK(!Options::IsPathOption("CategoryA.DestDir"));
	BOOST_CHECK(!Options::IsPathOption("Category1.DestDirX"));
}

BOOST_AUTO_TEST_CASE(ToolPathOptionIgnoresSurroundingBlanks)
{
	const fs::path tool = fs::temp_directory_path() / "nzbget-tool-path-test";
	{
		std::ofstream file(tool);
		file << "x";
	}

	const std::string spacedOpt = "UnrarCmd= " + fs::u8string(tool) + " ";
	Options::CmdOptList spacedCmd;
	spacedCmd.push_back(spacedOpt.c_str());
	Options spaced(&spacedCmd, nullptr);
	BOOST_CHECK_EQUAL(spaced.GetUnrarPath(), tool);

	const std::string argsOpt = "UnrarCmd=" + fs::u8string(tool) + " -x ";
	Options::CmdOptList argsCmd;
	argsCmd.push_back(argsOpt.c_str());
	Options withArgs(&argsCmd, nullptr);
	BOOST_CHECK_EQUAL(withArgs.GetUnrarPath(), tool);

	// blanks only means "not configured", same as an empty value
	Options::CmdOptList blankCmd;
	blankCmd.push_back("UnrarCmd=   ");
	Options blank(&blankCmd, nullptr);
	BOOST_CHECK(blank.GetUnrarPath().empty());

	std::error_code ec;
	fs::remove(tool, ec);
}

BOOST_AUTO_TEST_CASE(ParseServerQuotaTest)
{
	Options::CmdOptList cmdOpts;

	cmdOpts.push_back("Server1.Host=news1.mynewsserver.com");
	cmdOpts.push_back("Server1.Port=563");
	cmdOpts.push_back("Server1.Connections=4");
	cmdOpts.push_back("Server1.Quota=1048576");

	cmdOpts.push_back("Server2.Host=news2.mynewsserver.com");
	cmdOpts.push_back("Server2.Port=563");
	cmdOpts.push_back("Server2.Connections=4");

	cmdOpts.push_back("Server3.Host=news3.mynewsserver.com");
	cmdOpts.push_back("Server3.Port=563");
	cmdOpts.push_back("Server3.Connections=4");
	cmdOpts.push_back("Server3.Quota=-500");

	OptionsExtenderMock extender;
	Options options(&cmdOpts, &extender);

	BOOST_REQUIRE_EQUAL(extender.m_serverQuotas.size(), 3);
	BOOST_CHECK_EQUAL(extender.m_serverQuotas[0], 1048576);
	BOOST_CHECK_EQUAL(extender.m_serverQuotas[1], 0);
	BOOST_CHECK_EQUAL(extender.m_serverQuotas[2], 0);
}

BOOST_AUTO_TEST_CASE(ThreadOptionsDefaultToAutomatic)
{
	Options options(nullptr, nullptr);

	BOOST_CHECK_EQUAL(options.GetNetworkThreads(), 0);
	BOOST_CHECK_EQUAL(options.GetDiskThreads(), 0);
}

BOOST_AUTO_TEST_CASE(ThreadOptionsAreClampedToPoolLimit)
{
	Options::CmdOptList cmdOpts;
	cmdOpts.push_back("NetworkThreads=1000");
	cmdOpts.push_back("DiskThreads=-3");
	cmdOpts.push_back("ParThreads=1000");
	Options options(&cmdOpts, nullptr);

	BOOST_CHECK_EQUAL(options.GetNetworkThreads(), static_cast<int>(async::MAX_POOL_THREADS));
	BOOST_CHECK_EQUAL(options.GetDiskThreads(), 0);
	BOOST_CHECK_EQUAL(options.GetParThreads(), static_cast<int>(async::MAX_POOL_THREADS));
}

// A value wider than int saturates and then clamps; it must not wrap to 0, which would mean automatic.
BOOST_AUTO_TEST_CASE(ThreadOptionOutOfIntRangeIsClampedNotWrapped)
{
	Options::CmdOptList cmdOpts;
	cmdOpts.push_back("NetworkThreads=4294967296");
	Options options(&cmdOpts, nullptr);

	BOOST_CHECK_EQUAL(options.GetNetworkThreads(), static_cast<int>(async::MAX_POOL_THREADS));
}

BOOST_AUTO_TEST_CASE(ThreadOptionNotANumberFallsBackToAutomatic)
{
	Options::CmdOptList cmdOpts;
	cmdOpts.push_back("DiskThreads=abc");
	Options options(&cmdOpts, nullptr);

	BOOST_CHECK_EQUAL(options.GetDiskThreads(), 0);
}

// The range in each option's comment is documentation for users; it must match the clamp applied at load.
BOOST_AUTO_TEST_CASE(ShippedConfigDocumentsThreadRangeAndAutomaticDefault)
{
	std::ifstream in(std::string(NZBGET_SOURCE_DIR) + "/nzbget.conf");
	BOOST_REQUIRE(in.is_open());
	std::vector<std::string> lines;
	for (std::string line; std::getline(in, line);)
	{
		lines.push_back(line);
	}
	const std::regex range(R"(\(0-(\d+)\))");

	for (const char* key : {"NetworkThreads", "DiskThreads"})
	{
		const std::string assignment = std::string(key) + "=";
		const auto option =
			std::ranges::find_if(lines, [&](const std::string& line) { return line.starts_with(assignment); });
		BOOST_REQUIRE(option != lines.end());
		BOOST_CHECK_EQUAL(*option, assignment + "0");

		auto first = option;
		while (first != lines.begin() && (first - 1)->starts_with('#'))
		{
			--first;
		}
		const std::string comment = std::accumulate(first, option, std::string(),
													[](std::string joined, const std::string& line) { return joined + line + "\n"; });
		std::smatch match;
		BOOST_REQUIRE(std::regex_search(comment, match, range));
		BOOST_CHECK_EQUAL(std::stoul(match[1].str()), async::MAX_POOL_THREADS);
		BOOST_CHECK(comment.find("capped at the number of active server connections") != std::string::npos);
	}
}

// The WebUI texts repeat the option comments, so they must describe the same rule.
BOOST_AUTO_TEST_CASE(ShippedLocalesDescribeThreadOptions)
{
	std::ifstream in(std::string(NZBGET_SOURCE_DIR) + "/webui/locales.source.json");
	BOOST_REQUIRE(in.is_open());
	const std::string locales((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
	for (const char* key : {"config_desc_networkthreads", "config_desc_diskthreads"})
	{
		const size_t entry = locales.find(std::string("\"") + key + "\"");
		BOOST_REQUIRE(entry != std::string::npos);
		const std::string block = locales.substr(entry, locales.find('}', entry) - entry);
		BOOST_CHECK(block.find("capped at the number of active server connections") != std::string::npos);
	}
}

// The WebUI shows an option under the section header it sits below in the shipped config.
BOOST_AUTO_TEST_CASE(ShippedConfigPlacesParThreadsInPerformance)
{
	std::ifstream in(std::string(NZBGET_SOURCE_DIR) + "/nzbget.conf");
	BOOST_REQUIRE(in.is_open());
	std::vector<std::string> lines;
	for (std::string line; std::getline(in, line);)
	{
		lines.push_back(line);
	}
	const auto header = [&lines](std::string_view name)
	{
		return std::ranges::find_if(lines, [name](const std::string& line)
									{ return line.starts_with("### ") && line.find(name) != std::string::npos; });
	};
	const auto performance = header("PERFORMANCE");
	const auto extensions = header("EXTENSION SCRIPTS");
	const auto parThreads =
		std::ranges::find_if(lines, [](const std::string& line) { return line.starts_with("ParThreads="); });
	BOOST_REQUIRE(performance != lines.end());
	BOOST_REQUIRE(extensions != lines.end());
	BOOST_REQUIRE(parThreads != lines.end());
	BOOST_CHECK(performance < parThreads);
	BOOST_CHECK(parThreads < extensions);

	auto first = parThreads;
	while (first != lines.begin() && (first - 1)->starts_with('#'))
	{
		--first;
	}
	const std::string comment = std::accumulate(first, parThreads, std::string(),
												[](std::string joined, const std::string& line) { return joined + line + "\n"; });
	std::smatch match;
	BOOST_REQUIRE(std::regex_search(comment, match, std::regex(R"(\(0-(\d+)\))")));
	BOOST_CHECK_EQUAL(std::stoul(match[1].str()), async::MAX_POOL_THREADS);
}

BOOST_AUTO_TEST_CASE(ShippedLocalesNameThePerformanceSection)
{
	std::ifstream in(std::string(NZBGET_SOURCE_DIR) + "/webui/locales.source.json");
	BOOST_REQUIRE(in.is_open());
	const std::string locales((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
	BOOST_CHECK(locales.find("\"config_section_performance\"") != std::string::npos);
}

BOOST_AUTO_TEST_CASE(UrlProxyOptionsDefaultsAndOverrides)
{
	{
		Options options(nullptr, nullptr);
		BOOST_CHECK_EQUAL(std::string(options.GetUrlProxyHost()), "");
		BOOST_CHECK_EQUAL(options.GetUrlProxyPort(), 8080);
		BOOST_CHECK_EQUAL(std::string(options.GetUrlProxyUsername()), "");
		BOOST_CHECK_EQUAL(std::string(options.GetUrlProxyPassword()), "");
		BOOST_CHECK_EQUAL(std::string(options.GetUrlProxyBypass()), "");
	}

	{
		Options::CmdOptList cmdOpts;
		cmdOpts.push_back("UrlProxyHost=192.168.0.94");
		cmdOpts.push_back("UrlProxyPort=8118");
		cmdOpts.push_back("UrlProxyUsername=proxyuser");
		cmdOpts.push_back("UrlProxyPassword=proxypass");
		cmdOpts.push_back("UrlProxyBypass=192.168.0.0/16, .lan.local");

		Options options(&cmdOpts, nullptr);
		BOOST_CHECK_EQUAL(std::string(options.GetUrlProxyHost()), "192.168.0.94");
		BOOST_CHECK_EQUAL(options.GetUrlProxyPort(), 8118);
		BOOST_CHECK_EQUAL(std::string(options.GetUrlProxyUsername()), "proxyuser");
		BOOST_CHECK_EQUAL(std::string(options.GetUrlProxyPassword()), "proxypass");
		BOOST_CHECK_EQUAL(std::string(options.GetUrlProxyBypass()), "192.168.0.0/16, .lan.local");

		Options::GuardedOptEntries entries = options.GuardOptEntries();
		Options::OptEntry* passwordEntry = entries->FindOption(Options::URLPROXYPASSWORD.data());
		BOOST_REQUIRE(passwordEntry != nullptr);
		BOOST_CHECK(passwordEntry->Restricted());
	}
}

BOOST_AUTO_TEST_SUITE_END()
