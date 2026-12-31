list(APPEND TESTS_SRC
	${CMAKE_CURRENT_SOURCE_DIR}/queue/ArticleWriter.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/queue/DirectRenamer.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/queue/ArticleWriteSink.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/queue/QueueCoordinator.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/queue/NzbFile.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/queue/Deobfuscation.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/queue/ArchiveProcessor.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/queue/CompletedFile.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/queue/DownloadInfo.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/queue/PropagationDelay.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/queue/ArticleWriterFailure.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/queue/ProgressCommitGate.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/queue/HistoryCoordinator.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/queue/DiskState.cpp
)

file(COPY ${CMAKE_CURRENT_SOURCE_DIR}/testdata/nzbfile DESTINATION ${CMAKE_CURRENT_BINARY_DIR})
