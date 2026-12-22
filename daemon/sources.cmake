target_sources(libnzbget PRIVATE
	${CMAKE_SOURCE_DIR}/daemon/async/ExecutorPool.cpp
	${CMAKE_SOURCE_DIR}/daemon/disk/DiskComponent.cpp
	${CMAKE_SOURCE_DIR}/daemon/disk/OpenFiles.cpp
	${CMAKE_SOURCE_DIR}/daemon/disk/PositionalFile.cpp

	${CMAKE_SOURCE_DIR}/daemon/network/TcpTransport.cpp
	${CMAKE_SOURCE_DIR}/daemon/network/TlsTransport.cpp
	${CMAKE_SOURCE_DIR}/daemon/connect/Connection.cpp
	${CMAKE_SOURCE_DIR}/daemon/connect/TlsSocket.cpp
	${CMAKE_SOURCE_DIR}/daemon/connect/WebDownloader.cpp
	${CMAKE_SOURCE_DIR}/daemon/connect/NetworkSpeedTest.cpp

	${CMAKE_SOURCE_DIR}/daemon/network/nntp/LineReader.cpp
	${CMAKE_SOURCE_DIR}/daemon/network/Url.cpp
	${CMAKE_SOURCE_DIR}/daemon/network/Dial.cpp
	${CMAKE_SOURCE_DIR}/daemon/network/StreamConnector.cpp
	${CMAKE_SOURCE_DIR}/daemon/network/HostResolver.cpp
	${CMAKE_SOURCE_DIR}/daemon/network/TlsContexts.cpp
	${CMAKE_SOURCE_DIR}/daemon/network/DnsCache.cpp
	${CMAKE_SOURCE_DIR}/daemon/network/EndpointSelector.cpp
	${CMAKE_SOURCE_DIR}/daemon/network/http/Parser.cpp
	${CMAKE_SOURCE_DIR}/daemon/network/http/HttpClient.cpp
	${CMAKE_SOURCE_DIR}/daemon/network/NetworkComponent.cpp
	${CMAKE_SOURCE_DIR}/daemon/network/nntp/ArticleDecoder.cpp
	${CMAKE_SOURCE_DIR}/daemon/network/nntp/RawDecoder.cpp
	${CMAKE_SOURCE_DIR}/daemon/network/nntp/UuDecoder.cpp
	${CMAKE_SOURCE_DIR}/daemon/network/nntp/YencDecoder.cpp

	${CMAKE_SOURCE_DIR}/daemon/extension/CommandScript.cpp
	${CMAKE_SOURCE_DIR}/daemon/extension/FeedScript.cpp
	${CMAKE_SOURCE_DIR}/daemon/extension/NzbScript.cpp
	${CMAKE_SOURCE_DIR}/daemon/extension/PostScript.cpp
	${CMAKE_SOURCE_DIR}/daemon/extension/QueueScript.cpp
	${CMAKE_SOURCE_DIR}/daemon/extension/ScanScript.cpp
	${CMAKE_SOURCE_DIR}/daemon/extension/SchedulerScript.cpp
	${CMAKE_SOURCE_DIR}/daemon/extension/ScriptConfig.cpp
	${CMAKE_SOURCE_DIR}/daemon/extension/Extension.cpp
	${CMAKE_SOURCE_DIR}/daemon/extension/ExtensionLoader.cpp
	${CMAKE_SOURCE_DIR}/daemon/extension/ExtensionManager.cpp
	${CMAKE_SOURCE_DIR}/daemon/extension/ManifestFile.cpp

	${CMAKE_SOURCE_DIR}/daemon/feed/FeedCoordinator.cpp
	${CMAKE_SOURCE_DIR}/daemon/feed/FeedFile.cpp
	${CMAKE_SOURCE_DIR}/daemon/feed/FeedFilter.cpp
	${CMAKE_SOURCE_DIR}/daemon/feed/FeedInfo.cpp

	${CMAKE_SOURCE_DIR}/daemon/frontend/ColoredFrontend.cpp
	${CMAKE_SOURCE_DIR}/daemon/frontend/Frontend.cpp
	${CMAKE_SOURCE_DIR}/daemon/frontend/LoggableFrontend.cpp
	${CMAKE_SOURCE_DIR}/daemon/frontend/NCursesFrontend.cpp

	${CMAKE_SOURCE_DIR}/daemon/main/CommandLineParser.cpp
	${CMAKE_SOURCE_DIR}/daemon/main/DiskService.cpp
	${CMAKE_SOURCE_DIR}/daemon/main/Maintenance.cpp
	${CMAKE_SOURCE_DIR}/daemon/main/Options.cpp
	${CMAKE_SOURCE_DIR}/daemon/main/Scheduler.cpp
	${CMAKE_SOURCE_DIR}/daemon/main/StackTrace.cpp
	${CMAKE_SOURCE_DIR}/daemon/main/WorkState.cpp

	${CMAKE_SOURCE_DIR}/daemon/nntp/ArticleDownloader.cpp
	${CMAKE_SOURCE_DIR}/daemon/nntp/ArticleWriter.cpp
	${CMAKE_SOURCE_DIR}/daemon/nntp/Decoder.cpp
	${CMAKE_SOURCE_DIR}/daemon/nntp/NewsServer.cpp
	${CMAKE_SOURCE_DIR}/daemon/nntp/NntpConnection.cpp
	${CMAKE_SOURCE_DIR}/daemon/nntp/ServerPool.cpp
	${CMAKE_SOURCE_DIR}/daemon/nntp/StatMeter.cpp

	${CMAKE_SOURCE_DIR}/daemon/nserv/NntpServer.cpp
	${CMAKE_SOURCE_DIR}/daemon/nserv/NServFrontend.cpp
	${CMAKE_SOURCE_DIR}/daemon/nserv/NServMain.cpp
	${CMAKE_SOURCE_DIR}/daemon/nserv/NzbGenerator.cpp
	${CMAKE_SOURCE_DIR}/daemon/nserv/YEncoder.cpp

	${CMAKE_SOURCE_DIR}/daemon/postprocess/Cleanup.cpp
	${CMAKE_SOURCE_DIR}/daemon/postprocess/DirectUnpack.cpp
	${CMAKE_SOURCE_DIR}/daemon/postprocess/DupeMatcher.cpp
	${CMAKE_SOURCE_DIR}/daemon/postprocess/ParChecker.cpp
	${CMAKE_SOURCE_DIR}/daemon/postprocess/ParParser.cpp
	${CMAKE_SOURCE_DIR}/daemon/postprocess/ParRenamer.cpp
	${CMAKE_SOURCE_DIR}/daemon/postprocess/PrePostProcessor.cpp
	${CMAKE_SOURCE_DIR}/daemon/postprocess/RarReader.cpp
	${CMAKE_SOURCE_DIR}/daemon/postprocess/RarRenamer.cpp
	${CMAKE_SOURCE_DIR}/daemon/postprocess/Rename.cpp
	${CMAKE_SOURCE_DIR}/daemon/postprocess/Repair.cpp
	${CMAKE_SOURCE_DIR}/daemon/postprocess/UnpackController.cpp
	${CMAKE_SOURCE_DIR}/daemon/postprocess/PostUnpackRenamer.cpp
	${CMAKE_SOURCE_DIR}/daemon/postprocess/PostDownloadRenamer.cpp
	${CMAKE_SOURCE_DIR}/daemon/postprocess/CollectionAnalyzer.cpp

	${CMAKE_SOURCE_DIR}/daemon/queue/DirectRenamer.cpp
	${CMAKE_SOURCE_DIR}/daemon/queue/DiskState.cpp
	${CMAKE_SOURCE_DIR}/daemon/queue/DownloadInfo.cpp
	${CMAKE_SOURCE_DIR}/daemon/queue/DupeCoordinator.cpp
	${CMAKE_SOURCE_DIR}/daemon/queue/HistoryCoordinator.cpp
	${CMAKE_SOURCE_DIR}/daemon/queue/NzbFile.cpp
	${CMAKE_SOURCE_DIR}/daemon/queue/QueueCoordinator.cpp
	${CMAKE_SOURCE_DIR}/daemon/queue/QueueEditor.cpp
	${CMAKE_SOURCE_DIR}/daemon/queue/Scanner.cpp
	${CMAKE_SOURCE_DIR}/daemon/queue/UrlCoordinator.cpp
	${CMAKE_SOURCE_DIR}/daemon/queue/Deobfuscation.cpp
	${CMAKE_SOURCE_DIR}/daemon/queue/ArchiveProcessor.cpp

	${CMAKE_SOURCE_DIR}/daemon/remote/BinRpc.cpp
	${CMAKE_SOURCE_DIR}/daemon/remote/RemoteClient.cpp
	${CMAKE_SOURCE_DIR}/daemon/remote/RemoteServer.cpp
	${CMAKE_SOURCE_DIR}/daemon/remote/WebServer.cpp
	${CMAKE_SOURCE_DIR}/daemon/remote/XmlRpc.cpp
	${CMAKE_SOURCE_DIR}/daemon/remote/MessageBase.h

	${CMAKE_SOURCE_DIR}/daemon/util/FileSystem.cpp
	${CMAKE_SOURCE_DIR}/daemon/util/FileTypes.cpp
	${CMAKE_SOURCE_DIR}/daemon/util/Log.cpp
	${CMAKE_SOURCE_DIR}/daemon/util/NString.cpp
	${CMAKE_SOURCE_DIR}/daemon/util/Observer.cpp
	${CMAKE_SOURCE_DIR}/daemon/util/ScriptController.cpp
	${CMAKE_SOURCE_DIR}/daemon/util/Service.cpp
	${CMAKE_SOURCE_DIR}/daemon/util/Thread.cpp
	${CMAKE_SOURCE_DIR}/daemon/util/Util.cpp
	${CMAKE_SOURCE_DIR}/daemon/util/Json.cpp
	${CMAKE_SOURCE_DIR}/daemon/util/Xml.cpp
	${CMAKE_SOURCE_DIR}/daemon/util/Benchmark.cpp
	${CMAKE_SOURCE_DIR}/daemon/util/DataAnalytics.cpp
	${CMAKE_SOURCE_DIR}/daemon/util/OpenSSL.cpp
	${CMAKE_SOURCE_DIR}/daemon/util/SevenZip.cpp
	${CMAKE_SOURCE_DIR}/daemon/util/Unrar.cpp
	${CMAKE_SOURCE_DIR}/daemon/util/Unpack.cpp

	${CMAKE_SOURCE_DIR}/daemon/system/SystemInfo.cpp
	${CMAKE_SOURCE_DIR}/daemon/system/OS.cpp
	${CMAKE_SOURCE_DIR}/daemon/system/CPU.cpp

	${CMAKE_SOURCE_DIR}/daemon/systemhealth/SystemHealthService.cpp
	${CMAKE_SOURCE_DIR}/daemon/systemhealth/Status.cpp
	${CMAKE_SOURCE_DIR}/daemon/systemhealth/Validators.cpp
	${CMAKE_SOURCE_DIR}/daemon/systemhealth/SectionValidator.cpp
	${CMAKE_SOURCE_DIR}/daemon/systemhealth/SectionGroupValidator.cpp
	${CMAKE_SOURCE_DIR}/daemon/systemhealth/PathsValidator.cpp
	${CMAKE_SOURCE_DIR}/daemon/systemhealth/NewsServerValidator.cpp
	${CMAKE_SOURCE_DIR}/daemon/systemhealth/NewsServersValidator.cpp
	${CMAKE_SOURCE_DIR}/daemon/systemhealth/SchedulerTasksValidator.cpp
	${CMAKE_SOURCE_DIR}/daemon/systemhealth/SchedulerTaskValidator.cpp
	${CMAKE_SOURCE_DIR}/daemon/systemhealth/LoggingValidator.cpp
	${CMAKE_SOURCE_DIR}/daemon/systemhealth/ExtensionScriptsValidator.cpp
	${CMAKE_SOURCE_DIR}/daemon/systemhealth/UnpackValidator.cpp
	${CMAKE_SOURCE_DIR}/daemon/systemhealth/SecurityValidator.cpp
	${CMAKE_SOURCE_DIR}/daemon/systemhealth/IncomingNzbValidator.cpp
	${CMAKE_SOURCE_DIR}/daemon/systemhealth/FeedValidator.cpp
	${CMAKE_SOURCE_DIR}/daemon/systemhealth/FeedsValidator.cpp
	${CMAKE_SOURCE_DIR}/daemon/systemhealth/DownloadQueueValidator.cpp
	${CMAKE_SOURCE_DIR}/daemon/systemhealth/CheckAndRepairValidator.cpp
	${CMAKE_SOURCE_DIR}/daemon/systemhealth/CategoryValidator.cpp
	${CMAKE_SOURCE_DIR}/daemon/systemhealth/CategoriesValidator.cpp
	${CMAKE_SOURCE_DIR}/daemon/systemhealth/ConnectionValidator.cpp
	${CMAKE_SOURCE_DIR}/daemon/systemhealth/DisplayValidator.cpp
)

if(WIN32)
	target_sources(libnzbget PRIVATE
		${CMAKE_SOURCE_DIR}/daemon/windows/StdAfx.cpp
		${CMAKE_SOURCE_DIR}/daemon/windows/WinConsole.cpp
		${CMAKE_SOURCE_DIR}/daemon/windows/WinService.cpp
		${CMAKE_SOURCE_DIR}/daemon/util/Utf8.cpp
	)
	target_include_directories(libnzbget PUBLIC ${CMAKE_SOURCE_DIR}/platforms/windows)
endif()

target_include_directories(libnzbget PUBLIC
	${CMAKE_SOURCE_DIR}/daemon/async
	${CMAKE_SOURCE_DIR}/daemon/disk
	${CMAKE_SOURCE_DIR}/daemon/connect
	${CMAKE_SOURCE_DIR}/daemon/extension
	${CMAKE_SOURCE_DIR}/daemon/feed
	${CMAKE_SOURCE_DIR}/daemon/frontend
	${CMAKE_SOURCE_DIR}/daemon/main
	${CMAKE_SOURCE_DIR}/daemon/network
	${CMAKE_SOURCE_DIR}/daemon/network/http
	${CMAKE_SOURCE_DIR}/daemon/network/nntp
	${CMAKE_SOURCE_DIR}/daemon/nntp
	${CMAKE_SOURCE_DIR}/daemon/nserv
	${CMAKE_SOURCE_DIR}/daemon/postprocess
	${CMAKE_SOURCE_DIR}/daemon/queue
	${CMAKE_SOURCE_DIR}/daemon/remote
	${CMAKE_SOURCE_DIR}/daemon/system
	${CMAKE_SOURCE_DIR}/daemon/util
	${CMAKE_SOURCE_DIR}/daemon/systemhealth
)
