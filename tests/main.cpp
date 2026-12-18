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

#define BOOST_TEST_MODULE NZBGetTests
#include <boost/test/included/unit_test.hpp>

#include "ArticleWriter.h"
#include "AsyncRuntime.h"
#include "CommandScript.h"
#include "DiskState.h"
#include "DupeCoordinator.h"
#include "ExtensionManager.h"
#include "FeedCoordinator.h"
#include "HistoryCoordinator.h"
#include "Log.h"
#include "Maintenance.h"
#include "Options.h"
#include "PrePostProcessor.h"
#include "QueueCoordinator.h"
#include "QueueScript.h"
#include "Scanner.h"
#include "ScriptConfig.h"
#include "ServerPool.h"
#include "Service.h"
#include "StatMeter.h"
#include "SystemHealth.h"
#include "SystemInfo.h"
#include "UrlCoordinator.h"
#include "WorkState.h"

extern char** environ;
char* (*g_EnvironmentVariables)[];
int g_ArgumentCount;
char* (*g_Arguments)[];
Log* g_Log;
Options* g_Options;
WorkState* g_WorkState;
ServerPool* g_ServerPool;
std::atomic<AsyncRuntime*> g_App{nullptr};
QueueCoordinator* g_QueueCoordinator;
UrlCoordinator* g_UrlCoordinator;
StatMeter* g_StatMeter;
PrePostProcessor* g_PrePostProcessor;
HistoryCoordinator* g_HistoryCoordinator;
DupeCoordinator* g_DupeCoordinator;
DiskState* g_DiskState;
Scanner* g_Scanner;
FeedCoordinator* g_FeedCoordinator;
Maintenance* g_Maintenance;
ArticleCache* g_ArticleCache;
QueueScriptCoordinator* g_QueueScriptCoordinator;
ServiceCoordinator* g_ServiceCoordinator;
ScriptConfig* g_ScriptConfig;
CommandScriptLog* g_CommandScriptLog;
ExtensionManager::Manager* g_ExtensionManager;
System::SystemInfo* g_SystemInfo;
SystemHealth::Service* g_SystemHealth;

#ifdef _WIN32
#include "WinConsole.h"
WinConsole* g_WinConsole;
#endif

void Reload(){}
void ExitProc(){}

struct InitGlobals
{
	Options::CmdOptList m_cmdOpts;

	InitGlobals()
	{
		rapidyenc_decode_init();
		rapidyenc_crc_init();

		m_cmdOpts.push_back("SevenZipCmd=7z");
		m_cmdOpts.push_back("UnrarCmd=unrar");

		g_Log = new Log();
		g_Options = new Options(&m_cmdOpts, nullptr);
		g_EnvironmentVariables = (char*(*)[])environ;
		g_ArgumentCount = 0;
		g_Arguments = nullptr;
		g_WorkState = new WorkState();
		g_DiskState = new DiskState();
		g_ServerPool = new ServerPool();
		g_ServiceCoordinator = new ServiceCoordinator();
		g_Scanner = new Scanner();
		g_ExtensionManager = new ExtensionManager::Manager();
		g_StatMeter = new StatMeter();
#ifdef _WIN32
		WinConsole* g_WinConsole = new WinConsole();
#endif
	}

	~InitGlobals()
	{
		delete g_ServerPool;
		delete g_Log;
		delete g_Options;
		delete g_WorkState;
		delete g_DiskState;
		delete g_Scanner;
		delete g_ServiceCoordinator;
		delete g_ExtensionManager;
#ifdef _WIN32
		delete g_WinConsole;
#endif
	}
};

BOOST_GLOBAL_FIXTURE(InitGlobals);
