/*
 *  This file is part of nzbget. See <https://nzbget.com>.
 *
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
#include <string>
#include "ExtensionManager.h"
#include "Options.h"
#include "FileSystem.h"
#include "Scheduler.h"

BOOST_AUTO_TEST_SUITE(ExtensionTest)

// Forwards scheduler tasks to a real Scheduler, as the daemon does.
class SchedulerExtender final : public Options::Extender
{
public:
	Scheduler scheduler;

	void AddNewsServer(int, bool, const char*, const char*, int, int, int, const char*, const char*, bool, bool,
		const char*, int, int, int, int, bool, unsigned int, int) override {}
	void AddFeed(int, const char*, const char*, int, const char*, bool, bool, const char*,
		FeedInfo::CategorySource, int, const char*, unsigned int) override {}
	void AddTask(int id, int hours, int minutes, int weekDaysBits, Options::ESchedulerCommand command,
		const char* param) override
	{
		scheduler.AddTask(std::make_unique<Scheduler::Task>(id, hours, minutes, weekDaysBits,
			(Scheduler::ECommand)command, param));
	}
};

const fs::path CURRENT_PATH = fs::current_path();
const fs::path SCRIPTS_DIR = CURRENT_PATH / "scripts";
const std::string SCRIPTS_DIR_OPT = "ScriptDir=" + SCRIPTS_DIR.string();
const std::string EXTENSIONS = std::string("Extensions=") + "Extension2, Extension1, email; Extension1; Extension1";
const std::string ORDER = std::string("ScriptOrder=") + "Extension2, Extension1, email; Extension1; Extension1";

BOOST_AUTO_TEST_CASE(LoadExtensionsTest)
{
	Options::CmdOptList cmdOpts;
	cmdOpts.push_back(SCRIPTS_DIR_OPT.c_str());
	cmdOpts.push_back(EXTENSIONS.c_str());
	cmdOpts.push_back(ORDER.c_str());
	cmdOpts.push_back("NzbLog=no");
	Options options(&cmdOpts, nullptr);
	g_Options = &options;

	std::vector<std::string> correctOrder = { "Extension2", "Extension1", "email" };
	ExtensionManager::Manager manager;

	BOOST_REQUIRE(manager.LoadExtensions() == std::nullopt);
	size_t idx = 0;
	manager.ForEach([&](auto script)
		{
			if (idx < correctOrder.size())
			{
				BOOST_CHECK_EQUAL(correctOrder[idx], script->GetName());
			}
			++idx;
		}
	);
	BOOST_CHECK_EQUAL(idx, 4);
}

BOOST_AUTO_TEST_CASE(ShouldNotDeleteExtensionIfExtensionIsBusyTest)
{
	Options::CmdOptList cmdOpts;
	cmdOpts.push_back(SCRIPTS_DIR_OPT.c_str());
	cmdOpts.push_back(EXTENSIONS.c_str());
	cmdOpts.push_back(ORDER.c_str());
	cmdOpts.push_back("NzbLog=no");
	Options options(&cmdOpts, nullptr);
	g_Options = &options;
	ExtensionManager::Manager manager;

	BOOST_REQUIRE(manager.LoadExtensions() == std::nullopt);

	const auto busyExt = manager.FindIf([](auto script) { return true; });
	auto error = manager.DeleteExtension((*busyExt)->GetName());

	BOOST_CHECK_EQUAL(error.has_value(), true);
	BOOST_CHECK_EQUAL(error.value(), std::string("Deletion failed: Extension '") + (*busyExt)->GetName() + "' is currently in use");
}

BOOST_AUTO_TEST_CASE(DeleteExtensionTest)
{
	const fs::path workingDir = CURRENT_PATH / "DeleteExtensionTest_dir";
	const std::string scriptDirOpt = "ScriptDir=" + workingDir.string();

	BOOST_REQUIRE(fs::create_directory(workingDir));
	fs::copy(SCRIPTS_DIR, workingDir, fs::copy_options::recursive);

	Options::CmdOptList cmdOpts;
	cmdOpts.push_back(scriptDirOpt.c_str());
	cmdOpts.push_back(EXTENSIONS.c_str());
	cmdOpts.push_back(ORDER.c_str());
	cmdOpts.push_back("NzbLog=no");
	Options options(&cmdOpts, nullptr);
	g_Options = &options;
	ExtensionManager::Manager manager;

	BOOST_REQUIRE(manager.LoadExtensions() == std::nullopt);

	auto res = manager.DeleteExtension("email");
	const auto found = manager.FindIf([](auto script) 
		{ 
			return std::string("email") == script->GetName(); 
		}
	);

	BOOST_CHECK_EQUAL(res.has_value(), false);
	BOOST_CHECK_EQUAL(found.has_value(), false);
	BOOST_CHECK_EQUAL(fs::exists("Email"), false);

	fs::remove_all(workingDir);
}

BOOST_AUTO_TEST_CASE(ReloadingExtensionsDoesNotDuplicateSchedulerTasks)
{
	const fs::path workingDir = CURRENT_PATH / "ReloadingExtensions_dir";
	BOOST_REQUIRE(fs::create_directory(workingDir));
	std::ofstream script((workingDir / "Completion.py").string());
	script << "#!/bin/sh\n"
		   << "### TASK TIME: 10:00;10:30 ###\n"
		   << "### NZBGET SCHEDULER SCRIPT ###\n"
		   << "echo test\n";
	script.close();

	Options::CmdOptList cmdOpts;
	const std::string scriptDirOpt = "ScriptDir=" + workingDir.string();
	cmdOpts.push_back(scriptDirOpt.c_str());
	cmdOpts.push_back("Extensions=Completion");
	cmdOpts.push_back("NzbLog=no");
	SchedulerExtender extender;
	Options options(&cmdOpts, &extender);

	Options* oldOptions = g_Options;
	g_Options = &options;
	ExtensionManager::Manager manager;

	BOOST_REQUIRE(manager.LoadExtensions() == std::nullopt);
	const size_t tasksAfterFirstLoad = extender.scheduler.GetTasks().size();
	BOOST_REQUIRE_EQUAL(tasksAfterFirstLoad, 2);

	BOOST_REQUIRE(manager.LoadExtensions() == std::nullopt);
	BOOST_CHECK_EQUAL(extender.scheduler.GetTasks().size(), tasksAfterFirstLoad);

	g_Options = oldOptions;
	fs::remove_all(workingDir);
}

// Each of these stopped the program at the start.
BOOST_AUTO_TEST_CASE(DamagedExtensionsAreLeftOut)
{
	const fs::path dir = fs::temp_directory_path() / "nzbget-damaged-extensions";
	fs::remove_all(dir);

	const auto write = [&dir](const std::string& file, const std::string& text)
	{
		fs::create_directories((dir / file).parent_path());
		std::ofstream(dir / file) << text;
	};
	const auto manifest = [](const std::string& name, const std::string& options, const std::string& commands, const std::string& sections)
	{
		return R"({"main": "main.py", "name": ")" + name + R"(", "homepage": "", "kind": "QUEUE", "displayName": "", "version": "",
			"author": "", "license": "", "about": "", "queueEvents": "", "taskTime": "", "requirements": [], "description": [],
			"options": [)" + options + R"(], "commands": [)" + commands + R"(], "sections": [)" + sections + "]}";
	};
	const auto script = [](const std::string& text)
	{
		return "###\n### NZBGET QUEUE SCRIPT ###\n# About\n" + text + "\n### NZBGET QUEUE SCRIPT ###\n";
	};

	write("List/manifest.json", "[]");
	write("Text/manifest.json", "\"text\"");
	write("NoName/manifest.json", "{}");
	write("Option/manifest.json", manifest("Option", "\"x\"", "", ""));
	write("Command/manifest.json", manifest("Command", "", "1", ""));
	write("Section/manifest.json", manifest("Section", "", "", "null"));
	write("events.py", script("### QUEUE EVENTS:"));
	write("time.py", script("### TASK TIME:"));
	write("line.py", script("#\n# Description\n### OPTIONS ###\n###\n# Text\n#Name=value"));

	Options::CmdOptList cmdOpts;
	const std::string scriptDir = "ScriptDir=" + dir.string();
	cmdOpts.push_back(scriptDir.c_str());
	cmdOpts.push_back("NzbLog=no");
	Options options(&cmdOpts, nullptr);
	g_Options = &options;

	ExtensionManager::Manager manager;
	BOOST_CHECK(!manager.LoadExtensions());

	std::vector<std::string> names;
	manager.ForEach([&names](const auto script) { names.emplace_back(script->GetName()); });
	const std::vector<std::string> expected = { "Command", "Option", "Section", "events", "line", "time" };
	BOOST_CHECK_EQUAL_COLLECTIONS(names.begin(), names.end(), expected.begin(), expected.end());

	const auto line = manager.FindIf([](const auto script) { return !strcmp(script->GetName(), "line"); });
	BOOST_REQUIRE(line);
	BOOST_REQUIRE_EQUAL((*line)->GetOptions().size(), 1);
	BOOST_CHECK_EQUAL((*line)->GetOptions()[0].name, "Name");

	fs::remove_all(dir);
}

BOOST_AUTO_TEST_SUITE_END()
