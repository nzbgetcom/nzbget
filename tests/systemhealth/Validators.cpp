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
#include <string>
#include "FileSystem.h"
#include "Validators.h"
#include "SecurityValidator.h"
#include "Options.h"

#ifndef _WIN32
#include <sys/stat.h>
#endif

BOOST_AUTO_TEST_SUITE(SystemHealthTest)

using namespace SystemHealth;

struct TempDirFixture
{
	fs::path tempPath;

	TempDirFixture()
	{
		tempPath = fs::temp_directory_path() / fs::make_unique_filename();
		fs::create_directories(tempPath);
	}

	~TempDirFixture()
	{
		fs::error_code ec;
		fs::remove_all(tempPath, ec);
	}
};

BOOST_AUTO_TEST_SUITE(GeneralValidatorsSuite)

BOOST_AUTO_TEST_CASE(TestRequiredOption)
{
	Status s1 = RequiredOption("Username", "admin");
	BOOST_CHECK(s1.IsOk());

	Status s2 = RequiredOption("Username", "");
	BOOST_CHECK(s2.IsError());
	BOOST_CHECK(s2.GetMessage().find("is required") != std::string::npos);
}

BOOST_AUTO_TEST_CASE(TestRequiredPathOption)
{
	Status s1 = RequiredPathOption("OutputDir", "/tmp");
	BOOST_CHECK(s1.IsOk());

	Status s2 = RequiredPathOption("OutputDir", "");
	BOOST_CHECK(s2.IsError());
}

BOOST_AUTO_TEST_CASE(TestCheckPassword)
{
	Status s1 = CheckPassword("");
	BOOST_CHECK(s1.IsWarning());
	BOOST_CHECK(s1.GetMessage().find("empty") != std::string::npos);

	Status s2 = CheckPassword("12345");
	BOOST_CHECK(s2.IsInfo());
	BOOST_CHECK(s2.GetMessage().find("too short") != std::string::npos);

	Status s3 = CheckPassword("correcthorsebatterystaple");
	BOOST_CHECK(s3.IsOk());
}

BOOST_AUTO_TEST_CASE(TestCheckPositiveNum)
{
	BOOST_CHECK(CheckPositiveNum("Port", 8080).IsOk());
	BOOST_CHECK(CheckPositiveNum("Zero", 0).IsOk());

	Status s = CheckPositiveNum("Limit", -5);
	BOOST_CHECK(s.IsError());
	BOOST_CHECK(s.GetMessage().find("negative") != std::string::npos);
}

BOOST_AUTO_TEST_CASE(TestUniquePath)
{
	fs::path p1 = "/data/downloads";
	fs::path p2 = "/data/movies";
	fs::path duplicate = "/data/downloads";

	std::vector<std::pair<std::string_view, const fs::path&>> others = {{"DownloadDir", p1},
																		{"MovieDir", p2}};

	BOOST_CHECK(UniquePath("MusicDir", "/data/music", others).IsOk());

	BOOST_CHECK(UniquePath("EmptyDir", "", others).IsOk());

	Status s = UniquePath("InterimDir", duplicate, others);
	BOOST_CHECK(s.IsWarning());
	BOOST_CHECK(s.GetMessage().find("'InterimDir' and 'DownloadDir' are identical") !=
				std::string::npos);
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(NetworkValidatorsSuite)

BOOST_AUTO_TEST_CASE(TestValidHost)
{
	using namespace SystemHealth::Network;

	// Hostnames
	BOOST_CHECK(ValidHost("localhost", Connection::ipAuto).IsOk());
	BOOST_CHECK(ValidHost("google.com", Connection::ipAuto).IsOk());
	BOOST_CHECK(ValidHost("my-server-1", Connection::ipAuto).IsOk());
	BOOST_CHECK(ValidHost("sub.domain.example.com", Connection::ipAuto).IsOk());
	BOOST_CHECK(ValidHost("my_server_1", Connection::ipAuto).IsOk());
	BOOST_CHECK(ValidHost("_leading", Connection::ipAuto).IsOk());
	BOOST_CHECK(ValidHost("trailing_", Connection::ipAuto).IsOk());
	BOOST_CHECK(ValidHost("foo_bar.baz", Connection::ipAuto).IsOk());
	BOOST_CHECK(ValidHost("my-server_1", Connection::ipAuto).IsOk());
	BOOST_CHECK(ValidHost("a", Connection::ipAuto).IsOk());
	BOOST_CHECK(ValidHost(std::string(63, 'a'), Connection::ipAuto).IsOk());

	// IP literals
	BOOST_CHECK(ValidHost("192.168.0.1", Connection::ipAuto).IsOk());
	BOOST_CHECK(ValidHost("10.0.0.1", Connection::ipAuto).IsOk());
	BOOST_CHECK(ValidHost("::1", Connection::ipAuto).IsOk());
	BOOST_CHECK(ValidHost("2001:db8:1234:12:321::1", Connection::ipAuto).IsOk());
	BOOST_CHECK(ValidHost("::ffff:192.168.0.1", Connection::ipAuto).IsOk());

	BOOST_CHECK(ValidHost("", Connection::ipAuto).IsError());
	BOOST_CHECK(ValidHost("invalid char!", Connection::ipAuto).IsError());
	BOOST_CHECK(ValidHost("-foo", Connection::ipAuto).IsError());
	BOOST_CHECK(ValidHost("foo-", Connection::ipAuto).IsError());
	BOOST_CHECK(ValidHost("example..com", Connection::ipAuto).IsError());
	BOOST_CHECK(ValidHost("[foo]", Connection::ipAuto).IsError());
	BOOST_CHECK(ValidHost("[::1]", Connection::ipAuto).IsError());
	SystemHealth::Status bracketedStatus = ValidHost("[2001:db8:1234:12:321::1]", Connection::ipAuto);
	BOOST_CHECK(bracketedStatus.IsError());
	BOOST_CHECK(bracketedStatus.GetMessage().find("2001:db8:1234:12:321::1") != std::string::npos);
	BOOST_CHECK(ValidHost("2001:db8::1::1", Connection::ipAuto).IsError());
	BOOST_CHECK(ValidHost(std::string(64, 'a'), Connection::ipAuto).IsError());

	std::string longHost(300, 'a');
	BOOST_CHECK(ValidHost(longHost, Connection::ipAuto).IsError());

	// IPv4 / IPv6 version constraints
	BOOST_CHECK(ValidHost("192.168.0.1", Connection::ipV4).IsOk());
	BOOST_CHECK(ValidHost("2001:db8:1234:12:321::1", Connection::ipV6).IsOk());
	BOOST_CHECK(ValidHost("news.valid.com", Connection::ipV4).IsOk());
	BOOST_CHECK(ValidHost("news.valid.com", Connection::ipV6).IsOk());
	BOOST_CHECK(ValidHost("192.168.0.1", Connection::ipV6).IsError());
	BOOST_CHECK(ValidHost("2001:db8:1234:12:321::1", Connection::ipV4).IsError());
	BOOST_CHECK(ValidHost("::ffff:192.168.0.1", Connection::ipV4).IsError());

	SystemHealth::Status ipv4Mismatch = ValidHost("2001:db8:1234:12:321::1", Connection::ipV4);
	BOOST_CHECK(ipv4Mismatch.GetMessage().find("IPv4") != std::string::npos);
	SystemHealth::Status ipv6Mismatch = ValidHost("192.168.0.1", Connection::ipV6);
	BOOST_CHECK(ipv6Mismatch.GetMessage().find("IPv6") != std::string::npos);
}

BOOST_AUTO_TEST_CASE(TestValidPort)
{
	using namespace SystemHealth::Network;

	BOOST_CHECK(ValidPort(80).IsOk());
	BOOST_CHECK(ValidPort(65535).IsOk());

	BOOST_CHECK(ValidPort(0).IsError());
	BOOST_CHECK(ValidPort(-1).IsError());
	BOOST_CHECK(ValidPort(70000).IsError());
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_FIXTURE_TEST_SUITE(FilesystemValidatorsSuite, TempDirFixture)

BOOST_AUTO_TEST_CASE(TestFileExists)
{
	fs::path f = tempPath / "testfile.txt";

	Status s1 = SystemHealth::File::Exists(f);
	BOOST_CHECK(s1.IsError());
	BOOST_CHECK(s1.GetMessage().find("doesn't exist") != std::string::npos);

	{
		std::ofstream(f.c_str()) << "content";
	}
	BOOST_CHECK(SystemHealth::File::Exists(f).IsOk());

	fs::path d = tempPath / "subdir";
	fs::create_directory(d);
	Status s2 = SystemHealth::File::Exists(d);
	BOOST_CHECK(s2.IsError());
	BOOST_CHECK(s2.GetMessage().find("not a regular file") != std::string::npos);
}

BOOST_AUTO_TEST_CASE(TestFileNullOrConsoleDevice)
{
	fs::path f = tempPath / "testfile.txt";

	BOOST_CHECK(!SystemHealth::File::NullOrConsoleDevice(f));
	BOOST_CHECK(!SystemHealth::File::NullOrConsoleDevice(""));

	{
		std::ofstream(f.c_str()) << "content";
	}
	BOOST_CHECK(!SystemHealth::File::NullOrConsoleDevice(f));

	fs::path d = tempPath / "subdir";
	fs::create_directory(d);
	BOOST_CHECK(!SystemHealth::File::NullOrConsoleDevice(d));

#ifdef _WIN32
	BOOST_CHECK(SystemHealth::File::NullOrConsoleDevice("NUL"));
	BOOST_CHECK(SystemHealth::File::NullOrConsoleDevice("nul"));
	BOOST_CHECK(SystemHealth::File::NullOrConsoleDevice("CON"));
	BOOST_CHECK(SystemHealth::File::NullOrConsoleDevice("con"));
	BOOST_CHECK(SystemHealth::File::NullOrConsoleDevice("CONOUT$"));
	BOOST_CHECK(SystemHealth::File::NullOrConsoleDevice("C:\\path\\NUL"));
	BOOST_CHECK(!SystemHealth::File::NullOrConsoleDevice("C:\\path\\random.txt"));
#else
	BOOST_CHECK(SystemHealth::File::NullOrConsoleDevice("/dev/null"));
	BOOST_CHECK(SystemHealth::File::NullOrConsoleDevice("/dev/stdout"));
	BOOST_CHECK(SystemHealth::File::NullOrConsoleDevice("/dev/stderr"));
#endif
}

BOOST_AUTO_TEST_CASE(TestFileReadable)
{
	fs::path f = tempPath / "readable.txt";

	{
		std::ofstream(f.c_str()) << "data";
	}
	BOOST_CHECK(SystemHealth::File::Readable(f).IsOk());
}

BOOST_AUTO_TEST_CASE(TestFileWritable)
{
	fs::path f = tempPath / "writable.txt";

	BOOST_CHECK(SystemHealth::File::Writable(f).IsOk());

	fs::path d = tempPath / "writedir";
	fs::create_directory(d);

	Status s = SystemHealth::File::Writable(d);
	BOOST_CHECK(s.IsError());
}

BOOST_AUTO_TEST_CASE(TestFileExecutable)
{
#ifdef _WIN32
	fs::path exe = tempPath / "program.exe";
	fs::path bat = tempPath / "script.bat";
	fs::path txt = tempPath / "readme.txt";
	fs::path noext = tempPath / "binary";

	BOOST_CHECK(SystemHealth::File::Executable(exe).IsOk());
	BOOST_CHECK(SystemHealth::File::Executable(bat).IsOk());

	Status s1 = SystemHealth::File::Executable(txt);
	BOOST_CHECK(s1.IsError());
	BOOST_CHECK(s1.GetMessage().find("invalid extension") != std::string::npos);

	Status s2 = SystemHealth::File::Executable(noext);
	BOOST_CHECK(s2.IsError());
	BOOST_CHECK(s2.GetMessage().find("missing file extension") != std::string::npos);

#else
	fs::path script = tempPath / "script.sh";
	{
		std::ofstream(script.c_str()) << "#!/bin/bash";
	}

	Status s = SystemHealth::File::Executable(script);
	BOOST_CHECK(s.IsError());

	fs::permissions(script, fs::perms::owner_exec, fs::perm_options::add);
	BOOST_CHECK(SystemHealth::File::Executable(script).IsOk());
#endif
}

BOOST_AUTO_TEST_CASE(TestDirectoryExists)
{
	fs::path d = tempPath / "mydir";

	BOOST_CHECK(SystemHealth::Directory::Exists(d).IsError());

	fs::create_directory(d);
	BOOST_CHECK(SystemHealth::Directory::Exists(d).IsOk());

	fs::path f = tempPath / "fake_dir_file";
	{
		std::ofstream(f.c_str()) << "x";
	}
	Status s = SystemHealth::Directory::Exists(f);
	BOOST_CHECK(s.IsError());
	BOOST_CHECK(s.GetMessage().find("not a directory") != std::string::npos);
}

BOOST_AUTO_TEST_CASE(TestDirectoryWritable)
{
	fs::path d = tempPath / "writedir";
	fs::create_directory(d);

	BOOST_CHECK(SystemHealth::Directory::Writable(d).IsOk());
	BOOST_CHECK(!fs::exists(d / "nzbget_write_test.tmp"));
#ifndef _WIN32
	fs::permissions(d, fs::perms::owner_write, fs::perm_options::remove);
	BOOST_CHECK(SystemHealth::Directory::Writable(d).IsError());
	fs::permissions(d, fs::perms::owner_write, fs::perm_options::add);
#endif
}

BOOST_AUTO_TEST_CASE(TestDirectoryReadable)
{
	fs::path d = tempPath / "readdir";
	fs::create_directory(d);

	BOOST_CHECK(SystemHealth::Directory::Readable(d).IsOk());

#ifndef _WIN32
	fs::permissions(d, fs::perms::owner_read, fs::perm_options::remove);
	BOOST_CHECK(SystemHealth::Directory::Readable(d).IsError());
	fs::permissions(d, fs::perms::owner_read, fs::perm_options::add);
#endif
}

BOOST_AUTO_TEST_CASE(TestErrorMessagesPrintPathOnce)
{
	const fs::path missing = tempPath / "dir\\sub";
	const std::string plain = fs::u8string(missing);

	auto checkPlain = [&](const Status& s)
	{
		const std::string& msg = s.GetMessage();
		BOOST_CHECK(s.IsError());
		const size_t first = msg.find(plain);
		BOOST_REQUIRE(first != std::string::npos);
		BOOST_CHECK(msg.find(plain, first + 1) == std::string::npos);
		BOOST_CHECK(msg.find('"') == std::string::npos);
		BOOST_CHECK(msg.find("\\\\") == std::string::npos);
	};

	checkPlain(SystemHealth::Directory::Exists(missing));
	checkPlain(SystemHealth::Directory::Readable(missing));
	checkPlain(SystemHealth::File::Exists(missing));
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(SecurityValidatorsSuite)

namespace
{
	Status ValidateFormAuth(std::vector<const char*> options)
	{
		Options::CmdOptList cmdOpts = std::move(options);
		Options opts(&cmdOpts, nullptr);

		Options* oldOptions = g_Options;
		g_Options = &opts;
		SystemHealth::Security::FormAuthValidator validator(opts);
		Status status = validator.Validate();
		g_Options = oldOptions;

		return status;
	}
}

namespace
{
	template <typename TValidator>
	Status ValidateWith(std::vector<const char*> options)
	{
		Options::CmdOptList cmdOpts = std::move(options);
		Options opts(&cmdOpts, nullptr);

		Options* oldOptions = g_Options;
		g_Options = &opts;
		TValidator validator(opts);
		Status status = validator.Validate();
		g_Options = oldOptions;

		return status;
	}
}

BOOST_AUTO_TEST_CASE(TestEmptyControlPasswordWarns)
{
	Status s = ValidateWith<SystemHealth::Security::ControlPasswordValidator>({"ControlIP=0.0.0.0", "ControlUsername=", "ControlPassword="});
	BOOST_CHECK(s.IsWarning());
	BOOST_CHECK(s.GetMessage().find("JSON-P") != std::string::npos);
}

BOOST_AUTO_TEST_CASE(TestEmptyControlPasswordLocalIsInfo)
{
	Status s = ValidateWith<SystemHealth::Security::ControlPasswordValidator>({"ControlIP=127.0.0.1", "ControlUsername=", "ControlPassword="});
	BOOST_CHECK(s.IsInfo());
}

BOOST_AUTO_TEST_CASE(TestDefaultControlPasswordWarns)
{
	Status s = ValidateWith<SystemHealth::Security::ControlPasswordValidator>({"ControlIP=0.0.0.0", "ControlUsername=nzbget", "ControlPassword=tegbzn6789"});
	BOOST_CHECK(s.IsWarning());
	BOOST_CHECK(s.GetMessage().find("default") != std::string::npos);
}

BOOST_AUTO_TEST_CASE(TestDefaultControlPasswordLocalIsInfo)
{
	Status s = ValidateWith<SystemHealth::Security::ControlPasswordValidator>({"ControlIP=127.0.0.1", "ControlUsername=nzbget", "ControlPassword=tegbzn6789"});
	BOOST_CHECK(s.IsInfo());
}

BOOST_AUTO_TEST_CASE(TestControlPasswordSetIsOk)
{
	Status s = ValidateWith<SystemHealth::Security::ControlPasswordValidator>({"ControlUsername=admin", "ControlPassword=secret-password"});
	BOOST_CHECK(s.IsOk());
}

BOOST_AUTO_TEST_CASE(TestAuthorizedIpLocalControlIpIsOk)
{
	Status s = ValidateWith<SystemHealth::Security::AuthorizedIPValidator>({"ControlIP=127.0.0.1", "AuthorizedIP=192.168.1.0/24"});
	BOOST_CHECK(s.IsOk());
}

BOOST_AUTO_TEST_CASE(TestNoAuthorizedIpIsOk)
{
	Status s = ValidateWith<SystemHealth::Security::AuthorizedIPValidator>({"AuthorizedIP="});
	BOOST_CHECK(s.IsOk());
}

BOOST_AUTO_TEST_CASE(TestFormAuthDisabledIsInfo)
{
	Status s = ValidateFormAuth({"FormAuth=no", "ControlUsername=nzbget", "ControlPassword=secret"});
	BOOST_CHECK(s.IsInfo());
	BOOST_CHECK(s.GetMessage().find("is disabled") != std::string::npos);
	BOOST_CHECK(s.GetMessage().find("web-form login and session logout") != std::string::npos);
}

BOOST_AUTO_TEST_CASE(TestFormAuthNoUsersConfigured)
{
	Status s = ValidateFormAuth({"FormAuth=yes", "ControlUsername=", "ControlPassword=",
		"RestrictedUsername=", "RestrictedPassword=", "AddUsername=", "AddPassword="});
	BOOST_CHECK(s.IsWarning());
	BOOST_CHECK(s.GetMessage().find("no web users are configured") != std::string::npos);
}

BOOST_AUTO_TEST_CASE(TestFormAuthControlUserPartiallyConfiguredWarns)
{
	Status s1 = ValidateFormAuth({"FormAuth=yes", "ControlUsername=admin", "ControlPassword="});
	BOOST_CHECK(s1.IsWarning());
	BOOST_CHECK(s1.GetMessage().find("no web users are configured") != std::string::npos);

	Status s2 = ValidateFormAuth({"FormAuth=yes", "ControlUsername=", "ControlPassword=secret"});
	BOOST_CHECK(s2.IsWarning());
	BOOST_CHECK(s2.GetMessage().find("no web users are configured") != std::string::npos);
}

BOOST_AUTO_TEST_CASE(TestFormAuthControlUserConfigured)
{
	Status s = ValidateFormAuth({"FormAuth=yes", "ControlIP=127.0.0.1", "ControlUsername=nzbget",
		"ControlPassword=secret"});
	BOOST_CHECK(s.IsOk());
}

BOOST_AUTO_TEST_CASE(TestFormAuthRestrictedUserOnly)
{
	Status s = ValidateFormAuth({"FormAuth=yes", "ControlUsername=", "ControlPassword=",
		"RestrictedUsername=guest", "RestrictedPassword=guestpw"});
	BOOST_CHECK(s.IsInfo());
	BOOST_CHECK(s.GetMessage().find("restricted user") != std::string::npos);
}

BOOST_AUTO_TEST_CASE(TestFormAuthAddUserOnlyWarnsNoWebUsers)
{
	Status s = ValidateFormAuth({"FormAuth=yes", "ControlUsername=", "ControlPassword=",
		"AddUsername=dropper", "AddPassword=dropperpw"});
	BOOST_CHECK(s.IsWarning());
	BOOST_CHECK(s.GetMessage().find("no web users are configured") != std::string::npos);
}

BOOST_AUTO_TEST_CASE(TestFormAuthExposedOrLocal)
{
	Status s1 = ValidateFormAuth({"FormAuth=yes", "SecureControl=no", "ControlIP=127.0.0.1",
		"ControlUsername=nzbget", "ControlPassword=secret"});
	BOOST_CHECK(s1.IsOk());

	Status s2 = ValidateFormAuth({"FormAuth=yes", "SecureControl=no", "ControlIP=0.0.0.0",
		"ControlUsername=nzbget", "ControlPassword=secret"});
	BOOST_CHECK(s2.IsInfo());
	BOOST_CHECK(s2.GetMessage().find("outside your local network") != std::string::npos);
}

BOOST_AUTO_TEST_CASE(TestFormAuthSecureControlExposedIsOk)
{
	Status s = ValidateFormAuth({"FormAuth=yes", "SecureControl=yes", "SecurePort=6791",
		"ControlIP=0.0.0.0", "ControlUsername=nzbget", "ControlPassword=secret"});
	BOOST_CHECK(s.IsOk());
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE_END()
