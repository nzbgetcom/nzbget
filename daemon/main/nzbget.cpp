/*
 *  This file is part of nzbget. See <https://nzbget.com>.
 *
 *  Copyright (C) 2004 Sven Henkel <sidddy@users.sourceforge.net>
 *  Copyright (C) 2007-2019 Andrey Prygunkov <hugbug@users.sourceforge.net>
 *  Copyright (C) 2024-2026 Denis <denis@nzbget.com>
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

#include "ArticleWriteSink.h"
#include "ArticleWriter.h"
#include "Async.h"
#include "AsyncRuntime.h"
#include "ColoredFrontend.h"
#include "CommandLineParser.h"
#include "CommandScript.h"
#include "DiskComponent.h"
#include "DiskService.h"
#include "DiskState.h"
#include "DupeCoordinator.h"
#include "ExtensionManager.h"
#include "FeedCoordinator.h"
#include "FileSystem.h"
#include "HistoryCoordinator.h"
#include "Log.h"
#include "Maintenance.h"
#include "MessageBase.h"
#include "NCursesFrontend.h"
#include "NetworkComponent.h"
#include "NntpComponent.h"
#include "NzbFile.h"
#include "Options.h"
#include "PrePostProcessor.h"
#include "QueueCoordinator.h"
#include "QueueScript.h"
#include "RemoteClient.h"
#include "RemoteServer.h"
#include "Scanner.h"
#include "Scheduler.h"
#include "ScriptConfig.h"
#include "ServerPool.h"
#include "Service.h"
#include "StackTrace.h"
#include "StatMeter.h"
#include "SystemHealth.h"
#include "SystemInfo.h"
#include "Thread.h"
#include "UrlCoordinator.h"
#include "Util.h"
#include "WebServer.h"
#include "WorkState.h"

#ifdef WIN32
#include "WinService.h"
#include "WinConsole.h"
#include "WebDownloader.h"
#include "Utf8.h"
#endif
#ifndef DISABLE_NSERV
#include "NServMain.h"
#endif

#ifdef DEBUG
#include <sstream>
#include <iostream>
#endif

#include <atomic>
#include <locale>

// Prototypes
void RunMain();

// Globals
Log* g_Log;
Options* g_Options;
WorkState* g_WorkState;
ServerPool* g_ServerPool;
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

#ifdef WIN32
WinConsole* g_WinConsole;
#endif

int g_ArgumentCount;
char* (*g_EnvironmentVariables)[] = nullptr;
char* (*g_Arguments)[] = nullptr;

/*
 * Main entry point
 */
int main(int argc, char *argv[], char *argp[])
{
#ifdef WIN32
#ifdef _DEBUG
	_CrtSetReportMode(_CRT_WARN, _CRTDBG_MODE_FILE | _CRTDBG_MODE_DEBUG);
	_CrtSetReportFile(_CRT_WARN, _CRTDBG_FILE_STDERR);
	_CrtSetDbgFlag(_CRTDBG_ALLOC_MEM_DF | _CRTDBG_LEAK_CHECK_DF
#ifdef DEBUG_CRTMEMLEAKS
		| _CRTDBG_CHECK_CRT_DF | _CRTDBG_CHECK_ALWAYS_DF
#endif
		);
#endif

	SetConsoleOutputCP(CP_UTF8);
#endif

	setlocale(LC_CTYPE, "");

	Util::Init();
	rapidyenc_decode_init();
	rapidyenc_crc_init();

	g_ArgumentCount = argc;
	g_Arguments = (char*(*)[])argv;
	g_EnvironmentVariables = (char*(*)[])argp;

	if (argc > 1 && (!strcmp(argv[1], "--nserv")))
	{
#ifndef DISABLE_NSERV
		return NServMain(argc, argv);
#else
		printf("ERROR: Could not start NServ, the program was compiled without NServ\n");
		return 1;
#endif
	}

#ifdef WIN32
	InstallUninstallServiceCheck(argc, argv);
#endif

	srand((unsigned int)Util::CurrentTime());

#ifdef WIN32
	for (int i=0; i < argc; i++)
	{
		if (!strcmp(argv[i], "-D"))
		{
			AllocConsole(); // needed for sending CTRL+BREAK signal to child processes
			StartService(RunMain);
			return 0;
		}
	}
#endif

	RunMain();

	return 0;
}


class NZBGet final : public Options::Extender
{
public:
	~NZBGet() override;
	void Init(bool reload, AsyncRuntime& runtime);
	void Run();

	// Options::Extender
	void AddNewsServer(int id, bool active, const char* name, const char* host, int port, int ipVersion,
					   int pipelineMode, const char* user, const char* pass, bool joinGroup, bool tls,
					   const char* cipher, int maxConnections, int retention, int level, int group, bool optional,
					   unsigned int certVerificationfLevel, int quota = 0) override;
	void AddFeed(int id, const char* name, const char* url, int interval,
		const char* filter, bool backlog, bool pauseNzb, const char* category,
		FeedInfo::CategorySource categorySource, int priority, const char* feedScript,
		unsigned int certVerifLevel) override;
	void AddTask(int id, int hours, int minutes, int weekDaysBits,
		Options::ESchedulerCommand command, const char* param) override;
#ifdef WIN32
	void SetupFirstStart(const char* configFilename) override;
#endif

private:
	AsyncRuntime* m_runtime = nullptr;

	// globals
	std::unique_ptr<Log> m_log;
	std::unique_ptr<Options> m_options;
	std::unique_ptr<WorkState> m_workState;
	std::unique_ptr<ServerPool> m_serverPool;
	std::unique_ptr<UrlCoordinator> m_urlCoordinator;
	std::unique_ptr<StatMeter> m_statMeter;
	std::unique_ptr<PrePostProcessor> m_prePostProcessor;
	std::unique_ptr<HistoryCoordinator> m_historyCoordinator;
	std::unique_ptr<DupeCoordinator> m_dupeCoordinator;
	std::unique_ptr<DiskState> m_diskState;
	std::unique_ptr<Scanner> m_scanner;
	std::unique_ptr<FeedCoordinator> m_feedCoordinator;
	std::unique_ptr<Maintenance> m_maintenance;
	std::unique_ptr<ArticleCache> m_articleCache;
	std::unique_ptr<QueueScriptCoordinator> m_queueScriptCoordinator;
	std::unique_ptr<ServiceCoordinator> m_serviceCoordinator;
	std::unique_ptr<ScriptConfig> m_scriptConfig;
	std::unique_ptr<CommandScriptLog> m_commandScriptLog;
	std::unique_ptr<ExtensionManager::Manager> m_extensionManager;
	// Declared before the members holding executors of its io_context, so they are destroyed while it is still alive.
	std::unique_ptr<async::ExecutorPool> m_networkPool;
	// Pools are owned here: components borrow them and are stopped before the pools are destroyed.
	std::unique_ptr<async::ExecutorPool> m_diskPool;
	std::unique_ptr<async::ExecutorPool> m_controlPool;
	std::weak_ptr<network::http::HttpClient> m_httpClient; // the component owns the client; empty after its Stop()
	std::unique_ptr<System::SystemInfo> m_systemInfo;
	std::unique_ptr<SystemHealth::Service> m_systemHealth;

#ifdef WIN32
	std::unique_ptr<WinConsole> m_winConsole;
#endif

	// non-globals
	std::unique_ptr<Thread> m_frontend;
	std::unique_ptr<RemoteServer> m_remoteServer;
	std::unique_ptr<RemoteServer> m_remoteSecureServer;
	std::unique_ptr<DiskService> m_diskService;
	std::unique_ptr<Scheduler> m_scheduler;
	std::unique_ptr<CommandLineParser> m_commandLineParser;

	bool m_daemonized = false;

	void Final();
	void BootConfig();
	void CreateGlobals();
	void Cleanup();
	void PrintOptions();
	void ProcessDirect();
	void ProcessClientRequest();
	void ProcessWebGet();
	void ProcessSigVerify();
	void StartRemoteServer();
	void StopRemoteServer();
	void StartFrontend();
	void StopFrontend();
	void ProcessStandalone();
	void DoMainLoop();
	void AnnounceShutdown();
	void StopServices();
#ifndef WIN32
	void Daemonize();
#endif
};

std::atomic<AsyncRuntime*> g_App{nullptr};

NZBGet::~NZBGet()
{
	Cleanup();
}

namespace
{

network::http::HttpOptions MakeHttpOptions(const Options& options)
{
	network::http::HttpOptions httpOptions;
	const int urlTimeout = options.GetUrlTimeout();
	const auto timeout = urlTimeout > 0
		? std::chrono::milliseconds{std::chrono::seconds{urlTimeout}}
		: std::chrono::milliseconds::zero();
	httpOptions.connectTimeout = timeout;
	httpOptions.readTimeout = timeout;
	httpOptions.writeTimeout = timeout;
	httpOptions.proxy.host = options.GetUrlProxyHost() ? options.GetUrlProxyHost() : "";
	httpOptions.proxy.port = options.GetUrlProxyPort();
	httpOptions.proxy.username = options.GetUrlProxyUsername() ? options.GetUrlProxyUsername() : "";
	httpOptions.proxy.password = options.GetUrlProxyPassword() ? options.GetUrlProxyPassword() : "";
	httpOptions.proxy.bypass = options.GetUrlProxyBypass() ? options.GetUrlProxyBypass() : "";
	return httpOptions;
}

network::nntp::NntpComponentConfig MakeNntpConfig(const Options& options, ServerPool& serverPool,
												  disk::DiskComponent& disk)
{
	network::nntp::NntpComponentConfig config;
	config.servers = serverPool.NntpServers(std::chrono::seconds(options.GetArticleTimeout()));
	// Fixed at startup, so inactive servers count too: one switched on at runtime must find room in the queue.
	config.submitCapacity = network::nntp::MAX_PIPELINE_DEPTH * serverPool.ConfiguredConnections();
	config.sinkFactory = [&disk](const network::nntp::ArticleJob& job) { return MakeArticleWriteSink(disk, job); };
	config.articleRetries = options.GetArticleRetries();
	config.retryInterval = options.GetArticleInterval();
	// Below the 3 minutes RFC 3977 §3.1 asks servers to allow, so a compliant server does not close the session first.
	config.idleHold = std::chrono::seconds(120);
	config.crcCheck = options.GetCrcCheck();
	config.rawArticle = options.GetRawArticle();
	// Non-capturing: the component calls it on the network executor, where g_StatMeter is set.
	config.onReceivedBytes = [](int serverId, size_t bytes)
	{
		g_StatMeter->AddSpeedReading(static_cast<int>(bytes));
		ServerVolume::Stats stats;
		stats.bytes = static_cast<uint32>(bytes);
		stats.articles = {};
		g_StatMeter->AddServerStats(stats, serverId);
	};
	return config;
}

} // namespace

void NZBGet::Init(bool reload, AsyncRuntime& runtime)
{
	m_runtime = &runtime;

	m_log = std::make_unique<Log>();

	debug("nzbget %s", Util::VersionRevision());

	if (!reload)
	{
		Connection::Init();
	}

	CreateGlobals();

#ifdef WIN32
	m_winConsole->InitAppMode();
#endif

	BootConfig();

	if (g_Options->GetSystemHealthCheck())
	{
		m_systemHealth = std::make_unique<SystemHealth::Service>(
			*g_Options,
			*g_ServerPool->GetServers(),
			*g_FeedCoordinator->GetFeeds(),
			m_scheduler->GetTasks(),
			*g_Log);
		g_SystemHealth = m_systemHealth.get();

		const auto report = m_systemHealth->Diagnose();
		SystemHealth::Log(report);
	}

#ifndef WIN32
	mode_t uMask = static_cast<mode_t>(m_options->GetUMask());
	if (uMask < 01000)
	{
		/* set newly created file permissions */
		FileSystem::uMask = uMask;
		umask(FileSystem::uMask);
	}
	else
	{
		FileSystem::uMask = umask(0);
		umask(FileSystem::uMask);
	}

#ifdef DEBUG
	debug("Using %o umask", FileSystem::uMask);
#endif

#endif

	m_scanner->InitOptions();
	m_queueScriptCoordinator->InitOptions();

	if (m_commandLineParser->GetDaemonMode())
	{
#ifdef WIN32
		info("nzbget %s service-mode", Util::VersionRevision());
#else
		if (!reload)
		{
			Daemonize();
		}
		info("nzbget %s daemon-mode", Util::VersionRevision());
#endif
	}
	else if (m_options->GetServerMode())
	{
		info("nzbget %s server-mode", Util::VersionRevision());
	}
	else if (m_commandLineParser->GetRemoteClientMode())
	{
		info("nzbget %s remote-mode", Util::VersionRevision());
	}

	const size_t cores = static_cast<size_t>(Util::NumberOfCpuCores());
	const size_t connections = m_serverPool->ActiveConnections();
	const async::ThreadPlan threads = async::MakeThreadPlan(cores, connections,
															static_cast<size_t>(m_options->GetNetworkThreads()),
															static_cast<size_t>(m_options->GetDiskThreads()));
	if (m_options->GetNetworkThreads() > 2 * static_cast<int>(cores) ||
		m_options->GetDiskThreads() > 2 * static_cast<int>(cores))
	{
		warn("NetworkThreads or DiskThreads exceeds twice the CPU core count (%zu); extra threads may slow downloads "
			 "through context switching",
			 cores);
	}
	detail("Thread pools: %zu network, %zu disk (CPU cores: %zu, connections: %zu)", threads.network, threads.disk,
		   cores, connections);
	m_networkPool = std::make_unique<async::ExecutorPool>(threads.network);
	network::NetworkComponent& networkComponent = runtime.AddComponent<network::NetworkComponent>(
		network::NetworkComponent::Config{.certStore = m_options->GetCertStorePath(),
										  .certCheck = m_options->GetCertCheck(),
										  .http = MakeHttpOptions(*m_options)},
		m_networkPool->Next());
	auto certStore = networkComponent.GetCertStore();
	if (!certStore && m_options->GetCertCheck())
	{
		// Empty store, not nullptr: legacy TLS must fail verification instead of running unverified.
		certStore.reset(X509_STORE_new(), &X509_STORE_free);
	}
	TlsSocket::SetCertStore(certStore);
	m_httpClient = networkComponent.GetHttpClient();
	m_diskPool = std::make_unique<async::ExecutorPool>(threads.disk);
	disk::DiskComponent& diskComponent = runtime.AddComponent<disk::DiskComponent>(*m_diskPool, connections);
	m_articleCache = std::make_unique<ArticleCache>(diskComponent.Files());
	g_ArticleCache = m_articleCache.get();
	m_serverPool->NormalizeLevels();

	if (!m_commandLineParser->GetRemoteClientMode())
	{
		// before the queue component is created: its executor runs right away and asks for the used quota
		m_statMeter->Init();
	}

	m_controlPool = std::make_unique<async::ExecutorPool>(1);
	network::nntp::NntpComponent& nntpComponent = runtime.AddComponent<network::nntp::NntpComponent>(
		*m_networkPool, std::make_unique<network::nntp::DialConnectorFactory>(networkComponent.GetTlsContexts(), networkComponent.GetDnsCache(),
			networkComponent.GetEndpointSelector()),
		m_controlPool->At(0), MakeNntpConfig(*m_options, *m_serverPool, diskComponent));
	// Registered after NntpComponent: the runtime stops components in reverse order, so the queue stops first.
	g_QueueCoordinator = &runtime.AddComponent<QueueCoordinator>(m_controlPool->At(0), nntpComponent,
																diskComponent, diskComponent.Files());
	// Attaches to the download queue, so it is created after the queue component.
	m_prePostProcessor = std::make_unique<PrePostProcessor>();
	g_PrePostProcessor = m_prePostProcessor.get();

	info("using %s", m_options->GetConfigFilename());
	info("nzbget runs on %s:%i", m_options->GetControlIp(), m_options->GetControlPort());

#ifdef DEBUG
	std::stringstream ss;
	ss << *m_systemInfo;
	std::string line;
	while (std::getline(ss, line))
	{
		detail("%s", line.c_str());
	}
#endif

	InstallErrorHandler();
}

void NZBGet::Final()
{
	// Runs after StopRemoteServer() and before the runtime stops components: RPC and ServerPool reach them via g_App.
	if (m_runtime->GetShutdownRequest() != async::ShutdownRequest::Reload)
	{
		Connection::Final();
	}
}

void NZBGet::CreateGlobals()
{
#ifdef WIN32
	m_winConsole = std::make_unique<WinConsole>();
	g_WinConsole = m_winConsole.get();
#endif

	m_workState = std::make_unique<WorkState>();
	g_WorkState = m_workState.get();

	m_serviceCoordinator = std::make_unique<ServiceCoordinator>();
	g_ServiceCoordinator = m_serviceCoordinator.get();

	m_serverPool = std::make_unique<ServerPool>();
	g_ServerPool = m_serverPool.get();

	m_statMeter = std::make_unique<StatMeter>();
	g_StatMeter = m_statMeter.get();

	m_scanner = std::make_unique<Scanner>();
	g_Scanner = m_scanner.get();


	m_historyCoordinator = std::make_unique<HistoryCoordinator>();
	g_HistoryCoordinator = m_historyCoordinator.get();

	m_dupeCoordinator = std::make_unique<DupeCoordinator>();
	g_DupeCoordinator = m_dupeCoordinator.get();

	m_urlCoordinator = std::make_unique<UrlCoordinator>();
	g_UrlCoordinator = m_urlCoordinator.get();

	m_feedCoordinator = std::make_unique<FeedCoordinator>();
	g_FeedCoordinator = m_feedCoordinator.get();

	m_maintenance = std::make_unique<Maintenance>();
	g_Maintenance = m_maintenance.get();

	m_queueScriptCoordinator = std::make_unique<QueueScriptCoordinator>();
	g_QueueScriptCoordinator = m_queueScriptCoordinator.get();

	m_diskState = std::make_unique<DiskState>();
	g_DiskState = m_diskState.get();

	m_scriptConfig = std::make_unique<ScriptConfig>();
	g_ScriptConfig = m_scriptConfig.get();

	m_commandScriptLog = std::make_unique<CommandScriptLog>();
	g_CommandScriptLog = m_commandScriptLog.get();

	m_extensionManager = std::make_unique<ExtensionManager::Manager>();
	g_ExtensionManager = m_extensionManager.get();

	m_systemInfo = std::make_unique<System::SystemInfo>(
		[this]
		{
			if (auto client = m_httpClient.lock())
			{
				return System::FetchNetworkInfo(*client);
			}
			return System::Network{};
		});
	g_SystemInfo = m_systemInfo.get();

	m_scheduler = std::make_unique<Scheduler>();

	m_diskService = std::make_unique<DiskService>();
}

void NZBGet::BootConfig()
{
	debug("Parsing command line");
	m_commandLineParser = std::make_unique<CommandLineParser>(g_ArgumentCount, (const char**)(*g_Arguments));
	if (m_commandLineParser->GetPrintVersion())
	{
		printf("nzbget version: %s\n", Util::VersionRevision());
		exit(0);
	}
	if (m_commandLineParser->GetPrintUsage() || m_commandLineParser->GetErrors() || g_ArgumentCount <= 1)
	{
		m_commandLineParser->PrintUsage(((const char**)(*g_Arguments))[0]);
		exit(m_commandLineParser->GetPrintUsage() ? 0 : 1);
	}

	debug("Reading options");
	m_options = std::make_unique<Options>((*g_Arguments)[0], m_commandLineParser->GetConfigFilename(),
		m_commandLineParser->GetNoConfig(), (Options::CmdOptList*)m_commandLineParser->GetOptionList(), this);
	m_options->SetRemoteClientMode(m_commandLineParser->GetRemoteClientMode());
	m_options->SetServerMode(m_commandLineParser->GetServerMode());
	m_options->SetDaemonMode(m_commandLineParser->GetDaemonMode());
	m_workState->SetPauseDownload(m_commandLineParser->GetPauseDownload());
	m_workState->SetSpeedLimit(g_Options->GetDownloadRate());

	m_log->InitOptions();

	if (m_options->GetFatalError())
	{
		exit(1);
	}
	else if (m_options->GetConfigErrors() &&
		m_commandLineParser->GetClientOperation() == CommandLineParser::opClientNoOperation)
	{
		info("Pausing all activities due to errors in configuration");
		m_workState->SetPauseDownload(true);
		m_workState->SetPausePostProcess(true);
		m_workState->SetPauseScan(true);
	}


	m_scriptConfig->InitOptions();

	m_extensionManager->LoadExtensions();
}

void NZBGet::Cleanup()
{
	debug("Cleaning up global objects");

	if (m_options && m_commandLineParser->GetDaemonMode() && m_runtime->GetShutdownRequest() != async::ShutdownRequest::Reload && m_daemonized)
	{
		info("Deleting lock file");
		FileSystem::DeleteFile(m_options->GetLockFile());
	}

	g_UrlCoordinator = nullptr;
	g_PrePostProcessor = nullptr;
	g_Scanner = nullptr;
	g_HistoryCoordinator = nullptr;
	g_DupeCoordinator = nullptr;
	g_QueueCoordinator = nullptr;
	g_DiskState = nullptr;
	g_ScriptConfig = nullptr;
	g_ServerPool = nullptr;
	g_FeedCoordinator = nullptr;
	g_ArticleCache = nullptr;
	g_QueueScriptCoordinator = nullptr;
	g_Maintenance = nullptr;
	g_StatMeter = nullptr;
	g_CommandScriptLog = nullptr;
	g_ExtensionManager = nullptr;

#ifdef WIN32
	g_WinConsole = nullptr;
#endif
}

void NZBGet::ProcessDirect()
{
#ifdef DEBUG
	if (m_commandLineParser->GetTestBacktrace())
	{
		TestSegFault(); // never returns
	}
#endif

	if (m_commandLineParser->GetWebGet())
	{
		ProcessWebGet(); // never returns
	}

	if (m_commandLineParser->GetSigVerify())
	{
		ProcessSigVerify(); // never returns
	}

	// client request
	if (m_commandLineParser->GetClientOperation() != CommandLineParser::opClientNoOperation)
	{
		ProcessClientRequest(); // never returns
	}

	if (m_commandLineParser->GetPrintOptions())
	{
		PrintOptions(); // never returns
	}
}

void NZBGet::StartRemoteServer()
{
	if (!m_options->GetServerMode())
	{
		return;
	}

	WebProcessor::Init();
	m_remoteServer = std::make_unique<RemoteServer>(false);
	m_remoteServer->Start();

	if (m_options->GetSecureControl()
#ifndef WIN32
		&& !(m_options->GetControlIp() && m_options->GetControlIp()[0] == '/')
#endif
)
	{
		m_remoteSecureServer = std::make_unique<RemoteServer>(true);
		m_remoteSecureServer->Start();
	}
}

void NZBGet::StopRemoteServer()
{
	if (m_remoteServer)
	{
		debug("stopping RemoteServer");
		m_remoteServer->Stop();
	}

	if (m_remoteSecureServer)
	{
		debug("stopping RemoteSecureServer");
		m_remoteSecureServer->Stop();
	}

	int maxWaitMSec = 5000;
	while (((m_remoteServer && m_remoteServer->IsRunning()) ||
		(m_remoteSecureServer && m_remoteSecureServer->IsRunning())) &&
		maxWaitMSec > 0)
	{
		Util::Sleep(100);
		maxWaitMSec -= 100;
	}

	if (m_remoteServer && m_remoteServer->IsRunning())
	{
		m_remoteServer->ForceStop();
	}

	if (m_remoteSecureServer && m_remoteSecureServer->IsRunning())
	{
		m_remoteSecureServer->ForceStop();
	}

	maxWaitMSec = 5000;
	while (((m_remoteServer && m_remoteServer->IsRunning()) ||
		(m_remoteSecureServer && m_remoteSecureServer->IsRunning())) &&
		maxWaitMSec > 0)
	{
		Util::Sleep(100);
		maxWaitMSec -= 100;
	}

	if (m_remoteServer && m_remoteServer->IsRunning())
	{
		debug("Killing RemoteServer");
		m_remoteServer->Kill();
	}

	if (m_remoteSecureServer && m_remoteSecureServer->IsRunning())
	{
		debug("Killing RemoteSecureServer");
		m_remoteSecureServer->Kill();
	}

	debug("RemoteServer stopped");
}

void NZBGet::StartFrontend()
{
	if (!m_commandLineParser->GetDaemonMode())
	{
		switch (m_options->GetOutputMode())
		{
		case Options::omNCurses:
#ifndef DISABLE_CURSES
			m_frontend = std::make_unique<NCursesFrontend>();
			break;
#endif

		case Options::omColored:
			m_frontend = std::make_unique<ColoredFrontend>();
			break;

		case Options::omLoggable:
			m_frontend = std::make_unique<LoggableFrontend>();
			break;
		}
	}

	if (m_frontend)
	{
		m_frontend->Start();
	}
}

void NZBGet::StopFrontend()
{
	if (m_frontend)
	{
		// a remote client's frontend is the user's UI: it ends by itself, or on a shutdown request
		const bool remoteClient = m_commandLineParser->GetRemoteClientMode();
		bool stopSent = false;
		while (m_frontend->IsRunning())
		{
			if (!stopSent && (!remoteClient || m_runtime->HasShutdownRequest()))
			{
				m_frontend->Stop();
				stopSent = true;
			}
			Util::Sleep(50);
		}
		debug("Frontend stopped");
	}
}

void NZBGet::ProcessStandalone()
{
	const char* category = m_commandLineParser->GetAddCategory() ? m_commandLineParser->GetAddCategory() : "";
	NzbFile nzbFile(m_commandLineParser->GetArgFilename(), category);
	if (!nzbFile.Parse())
	{
		printf("Parsing NZB-document %s failed\n\n",
			m_commandLineParser->GetArgFilename() ? m_commandLineParser->GetArgFilename() : "N/A");
		return;
	}
	std::unique_ptr<NzbInfo> nzbInfo = nzbFile.DetachNzbInfo();

	if (!nzbFile.GetPassword().empty())
	{
		nzbInfo->GetParameters()->SetParameter("*Unpack:Password", nzbFile.GetPassword().c_str());
	}

	m_scanner->InitPPParameters(category, nzbInfo->GetParameters(), false);
	g_QueueCoordinator->AddNzbFileToQueue(std::move(nzbInfo), nullptr, false);
}

void NZBGet::DoMainLoop()
{
	debug("Entering main program loop");
	g_QueueCoordinator->Start();

#ifdef WIN32
	m_winConsole->Start();
#endif
	m_urlCoordinator->Start();
	m_prePostProcessor->Start();
	m_feedCoordinator->Start();
	m_serviceCoordinator->Start();
	if (m_options->GetArticleCache() > 0)
	{
		m_articleCache->Start();
	}

	// enter main program-loop
	bool servicesStopping = false;
	while (m_urlCoordinator->IsRunning() || m_prePostProcessor->IsRunning() || m_feedCoordinator->IsRunning() ||
		   m_serviceCoordinator->IsRunning() ||
#ifdef WIN32
		   m_winConsole->IsRunning() ||
#endif
		   m_articleCache->IsRunning())
	{
		if (!servicesStopping && m_runtime->HasShutdownRequest())
		{
			AnnounceShutdown();
			StopServices();
			servicesStopping = true;
		}

		if (!m_options->GetServerMode() && !g_QueueCoordinator->HasMoreJobs() && !m_urlCoordinator->HasMoreJobs() &&
			!m_prePostProcessor->HasMoreJobs())
		{
			// Standalone-mode: download completed
			if (!g_QueueCoordinator->IsStopped())
			{
				g_QueueCoordinator->Stop();
			}
			if (!m_urlCoordinator->IsStopped())
			{
				m_urlCoordinator->Stop();
			}
			if (!m_prePostProcessor->IsStopped())
			{
				m_prePostProcessor->Stop();
			}
			if (!m_feedCoordinator->IsStopped())
			{
				m_feedCoordinator->Stop();
			}
			if (!m_articleCache->IsStopped())
			{
				m_articleCache->Stop();
			}
			if (!m_serviceCoordinator->IsStopped())
			{
				m_serviceCoordinator->Stop();
			}
		}
		Util::Sleep(100);

		if (m_options->GetServerMode() && !servicesStopping)
		{
			m_runtime->WaitForShutdown();
		}
	}

	debug("Main program loop terminated");
}

void NZBGet::Run()
{
	ProcessDirect();

	StartRemoteServer();
	StartFrontend();

	if (!m_commandLineParser->GetRemoteClientMode())
	{
		if (!m_commandLineParser->GetServerMode())
		{
			ProcessStandalone();
		}

		DoMainLoop();
	}

	ScriptController::TerminateAll();

	StopRemoteServer();
	StopFrontend();

	Final();
}

void NZBGet::ProcessClientRequest()
{
	RemoteClient Client;
	bool ok = false;

	switch (m_commandLineParser->GetClientOperation())
	{
		case CommandLineParser::opClientRequestListFiles:
			ok = Client.RequestServerList(true, false, m_commandLineParser->GetMatchMode() == CommandLineParser::mmRegEx ? m_commandLineParser->GetEditQueueText() : nullptr);
			break;

		case CommandLineParser::opClientRequestListGroups:
			ok = Client.RequestServerList(false, true, m_commandLineParser->GetMatchMode() == CommandLineParser::mmRegEx ? m_commandLineParser->GetEditQueueText() : nullptr);
			break;

		case CommandLineParser::opClientRequestListStatus:
			ok = Client.RequestServerList(false, false, nullptr);
			break;

		case CommandLineParser::opClientRequestDownloadPause:
			ok = Client.RequestServerPauseUnpause(true, rpDownload);
			break;

		case CommandLineParser::opClientRequestDownloadUnpause:
			ok = Client.RequestServerPauseUnpause(false, rpDownload);
			break;

		case CommandLineParser::opClientRequestSetRate:
			ok = Client.RequestServerSetDownloadRate(m_commandLineParser->GetSetRate());
			break;

		case CommandLineParser::opClientRequestDumpDebug:
			ok = Client.RequestServerDumpDebug();
			break;

		case CommandLineParser::opClientRequestEditQueue:
			ok = Client.RequestServerEditQueue((DownloadQueue::EEditAction)m_commandLineParser->GetEditQueueAction(),
				m_commandLineParser->GetEditQueueOffset(), m_commandLineParser->GetEditQueueText(),
				m_commandLineParser->GetEditQueueIdList(), m_commandLineParser->GetEditQueueNameList(),
				(ERemoteMatchMode)m_commandLineParser->GetMatchMode());
			break;

		case CommandLineParser::opClientRequestLog:
			ok = Client.RequestServerLog(m_commandLineParser->GetLogLines());
			break;

		case CommandLineParser::opClientRequestShutdown:
			ok = Client.RequestServerShutdown();
			break;

		case CommandLineParser::opClientRequestReload:
			ok = Client.RequestServerReload();
			break;

		case CommandLineParser::opClientRequestDownload:
			ok = Client.RequestServerDownload(
				m_commandLineParser->GetAddNzbFilename(),
				m_commandLineParser->GetArgFilename(),
				m_commandLineParser->GetAddCategory(),
				m_commandLineParser->GetAutoCategory(),
				m_commandLineParser->GetAddTop(),
				m_commandLineParser->GetAddPaused(),
				m_commandLineParser->GetAddPriority(),
				m_commandLineParser->GetAddDupeKey(),
				m_commandLineParser->GetAddDupeMode(),
				m_commandLineParser->GetAddDupeScore());
			break;

		case CommandLineParser::opClientRequestVersion:
			ok = Client.RequestServerVersion();
			break;

		case CommandLineParser::opClientRequestPostQueue:
			ok = Client.RequestPostQueue();
			break;

		case CommandLineParser::opClientRequestWriteLog:
			ok = Client.RequestWriteLog(m_commandLineParser->GetWriteLogKind(), m_commandLineParser->GetLastArg());
			break;

		case CommandLineParser::opClientRequestScanAsync:
			ok = Client.RequestScan(false);
			break;

		case CommandLineParser::opClientRequestScanSync:
			ok = Client.RequestScan(true);
			break;

		case CommandLineParser::opClientRequestPostPause:
			ok = Client.RequestServerPauseUnpause(true, rpPostProcess);
			break;

		case CommandLineParser::opClientRequestPostUnpause:
			ok = Client.RequestServerPauseUnpause(false, rpPostProcess);
			break;

		case CommandLineParser::opClientRequestScanPause:
			ok = Client.RequestServerPauseUnpause(true, rpScan);
			break;

		case CommandLineParser::opClientRequestScanUnpause:
			ok = Client.RequestServerPauseUnpause(false, rpScan);
			break;

		case CommandLineParser::opClientRequestHistory:
		case CommandLineParser::opClientRequestHistoryAll:
			ok = Client.RequestHistory(m_commandLineParser->GetClientOperation() == CommandLineParser::opClientRequestHistoryAll);
			break;

		case CommandLineParser::opClientNoOperation:
			return;
	}

	exit(ok ? 0 : 1);
}

void NZBGet::ProcessWebGet()
{
	WebDownloader downloader;
	downloader.SetUrl(m_commandLineParser->GetLastArg());
	downloader.SetForce(true);
	downloader.SetRetry(false);
	downloader.SetOutputFilename(m_commandLineParser->GetWebGetFilename());
	downloader.SetInfoName("WebGet");

	WebDownloader::EStatus status = downloader.DownloadWithRedirects(5);
	bool ok = status == WebDownloader::adFinished;

	exit(ok ? 0 : 1);
}

void NZBGet::ProcessSigVerify()
{
	bool ok = Maintenance::VerifySignature(m_commandLineParser->GetLastArg(),
		m_commandLineParser->GetSigFilename(), m_commandLineParser->GetPubKeyFilename());
	exit(ok ? 93 : 1);
}

void NZBGet::AnnounceShutdown()
{
	info(m_runtime->GetShutdownRequest() == async::ShutdownRequest::Reload ? "Reloading, please wait..." : "Stopping, please wait...");
}

void NZBGet::StopServices()
{
	debug("Stopping QueueCoordinator");
	m_serviceCoordinator->Stop();
	g_QueueCoordinator->Stop();
	m_urlCoordinator->Stop();
	m_prePostProcessor->Stop();
	m_feedCoordinator->Stop();
	m_articleCache->Stop();
	m_queueScriptCoordinator->Stop();
#ifdef WIN32
	m_winConsole->Stop();
#endif
}

void NZBGet::PrintOptions()
{
	for (Options::OptEntry& optEntry : g_Options->GuardOptEntries())
	{
		printf("%s = \"%s\"\n", optEntry.GetName(), optEntry.GetValue());
	}
	exit(0);
}

#ifndef WIN32
void NZBGet::Daemonize()
{
	int f = fork();
	if (f < 0) exit(1); /* fork error */
	if (f > 0) exit(0); /* parent exits */

	/* child (daemon) continues */
	m_daemonized = true;

	// obtain a new process group
	setsid();

	// handle standart I/O
	int d = open("/dev/null", O_RDWR);
	dup2(d, 0);
	dup2(d, 1);
	dup2(d, 2);
	close(d);

	// set up lock-file
	int lfp = -1;
	if (!Util::EmptyStr(m_options->GetLockFile()))
	{
		int flags = O_RDWR | O_CREAT;
#ifdef O_NOFOLLOW
		flags |= O_NOFOLLOW;
#endif
#ifdef O_CLOEXEC
		flags |= O_CLOEXEC;
#endif
		lfp = open(m_options->GetLockFile(), flags, 0640);
		if (lfp < 0)
		{
			error("Starting daemon failed: could not create lock-file %s", m_options->GetLockFile());
			exit(1);
		}

		struct stat lockFileStat;
		if (fstat(lfp, &lockFileStat) != 0 || !S_ISREG(lockFileStat.st_mode))
		{
			error("Starting daemon failed: lock-file %s is not a regular file", m_options->GetLockFile());
			close(lfp);
			exit(1);
		}

#ifdef HAVE_LOCKF
		if (lockf(lfp, F_TLOCK, 0) < 0)
#else
		if (flock(lfp, LOCK_EX) < 0)
#endif
		{
			error("Starting daemon failed: could not acquire lock on lock-file %s", m_options->GetLockFile());
			exit(1);
		}
	}

	/* Backward compatibility with QNAP which doesn't have a "root" user,
	but for historical reasons in nzbget.conf we use "root" as the default value in DaemonUsername
	which causes problems when running nzbget as a daemon on QNAP. */
	bool backwardCompRoot = strcmp(m_options->GetDaemonUsername(), "root") == 0;

	/* Drop user if there is one, and we were run as root */
	if (!backwardCompRoot && (getuid() == 0 || geteuid() == 0))
	{
		struct passwd *pw = getpwnam(m_options->GetDaemonUsername());
		if (pw == nullptr)
		{
			error("Starting daemon failed: invalid DaemonUsername");
			exit(1);
		}

		if (lfp > -1)
		{
			fchown(lfp, pw->pw_uid, pw->pw_gid);
		}

		// Set aux groups to null, configure primary and aux groups, and then assign uid
		if (setgroups(0, (const gid_t*)0) ||
				setgid(pw->pw_gid) ||
				initgroups(m_options->GetDaemonUsername(), pw->pw_gid) ||
				setuid(pw->pw_uid))
		{
			error("Starting daemon failed: could not drop privileges");
			exit(1);
		}
	}

	// record pid to lockfile
	if (lfp > -1)
	{
		BString<100> str("%d\n", getpid());
		write(lfp, str, strlen(str));
	}

	// ignore unwanted signals
	signal(SIGCHLD, SIG_IGN);
	signal(SIGTSTP, SIG_IGN);
	signal(SIGTTOU, SIG_IGN);
	signal(SIGTTIN, SIG_IGN);
}
#endif

void NZBGet::AddNewsServer(int id, bool active, const char* name, const char* host, int port, int ipVersion,
						   int pipelineMode, const char* user, const char* pass, bool joinGroup, bool tls,
						   const char* cipher, int maxConnections, int retention, int level, int group, bool optional,
						   unsigned int certVerificationfLevel, int quota)
{
	m_serverPool->AddServer(std::make_unique<NewsServer>(id, active, name, host, port, ipVersion, pipelineMode, user,
														 pass, joinGroup, tls, cipher, maxConnections, retention, level,
														 group, optional, certVerificationfLevel, quota));
}

void NZBGet::AddFeed(int id, const char* name, const char* url, int interval, const char* filter,
	bool backlog, bool pauseNzb, const char* category, FeedInfo::CategorySource categorySource, int priority, const char* feedScript,
	unsigned int certVeriflevel)
{
	m_feedCoordinator->AddFeed(std::make_unique<FeedInfo>(id, name, url, backlog, interval, filter,
		pauseNzb, category, categorySource, priority, feedScript, certVeriflevel));
}

void NZBGet::AddTask(int id, int hours, int minutes, int weekDaysBits,
	Options::ESchedulerCommand command, const char* param)
{
	m_scheduler->AddTask(std::make_unique<Scheduler::Task>(id, hours, minutes, weekDaysBits,
		(Scheduler::ECommand)command, param));
}

#ifdef WIN32
void NZBGet::SetupFirstStart(const char* configFilename)
{
	m_winConsole->SetupFirstStart(configFilename);
}
#endif

void RunMain()
{
	bool failed = false;
	{
		AsyncRuntime runtime;
		g_App = &runtime;
		try
		{
			runtime.Run();
		}
		catch (const std::exception& e)
		{
			error("Could not start NZBGet: %s", e.what());
			failed = true;
		}
		catch (...)
		{
			error("Could not start NZBGet: unknown error");
			failed = true;
		}
		g_App = nullptr;
	}
	if (failed)
	{
		exit(EXIT_FAILURE);
	}
}

void Reload()
{
	AsyncRuntime* runtime = g_App.load();
	if (runtime)
	{
		runtime->Stop(async::ShutdownRequest::Reload);
	}
}

void ExitProc()
{
	AsyncRuntime* runtime = g_App.load();
	if (runtime)
	{
		runtime->Stop(async::ShutdownRequest::Stop);
	}
}
