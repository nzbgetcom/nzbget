# Built-in web-interface.
#
# With EMBED_WEBUI=ON (default) the files of the "webui" folder are compiled into the program, so it serves
# the web-interface without any files on disk: when the option WebDir is empty, and for every file that is
# missing in WebDir. A file that exists in WebDir is still served from there, so installed packages and
# local changes to the web-interface keep working as before.
#
# The files are stored gzip-compressed (about 1.6 MB instead of 5.7 MB) and sent as they are to browsers,
# which all accept gzip; only builds with DISABLE_GZIP store them uncompressed, because the program then has
# no zlib to unpack them for clients that do not accept gzip.
#
# The configuration template (nzbget.conf) is built in too and used by the settings page when the file
# from the option ConfigTemplate cannot be read. It is never served over HTTP.

option(EMBED_WEBUI "Build the web-interface into the program" ON)

set(EMBEDDED_WEBUI_SOURCE_DIR ${CMAKE_SOURCE_DIR}/webui)
set(EMBEDDED_WEBUI_OUTPUT ${CMAKE_BINARY_DIR}/generated/EmbeddedWebUiData.cpp)

if(DISABLE_GZIP)
	set(EMBEDDED_WEBUI_COMPRESS OFF)
else()
	set(EMBEDDED_WEBUI_COMPRESS ON)
endif()

# Re-run the generator when a file of the web-interface changes; CONFIGURE_DEPENDS also notices added or
# removed files at the next build.
set(EMBEDDED_WEBUI_DEPENDS ${CMAKE_SOURCE_DIR}/cmake/GenerateEmbeddedWebUi.cmake)
if(EMBED_WEBUI)
	file(GLOB_RECURSE EMBEDDED_WEBUI_FILES CONFIGURE_DEPENDS ${EMBEDDED_WEBUI_SOURCE_DIR}/*)
	list(APPEND EMBEDDED_WEBUI_DEPENDS ${EMBEDDED_WEBUI_FILES} ${CMAKE_SOURCE_DIR}/nzbget.conf)
endif()

add_custom_command(
	OUTPUT ${EMBEDDED_WEBUI_OUTPUT}
	COMMAND ${CMAKE_COMMAND}
		-DSOURCE_DIR=${EMBEDDED_WEBUI_SOURCE_DIR}
		-DCONFIG_TEMPLATE=${CMAKE_SOURCE_DIR}/nzbget.conf
		-DOUTPUT=${EMBEDDED_WEBUI_OUTPUT}
		-DWORK_DIR=${CMAKE_BINARY_DIR}/generated/webui-gz
		-DENABLED=${EMBED_WEBUI}
		-DCOMPRESS=${EMBEDDED_WEBUI_COMPRESS}
		-P ${CMAKE_SOURCE_DIR}/cmake/GenerateEmbeddedWebUi.cmake
	DEPENDS ${EMBEDDED_WEBUI_DEPENDS}
	COMMENT "Embedding the web-interface (EMBED_WEBUI=${EMBED_WEBUI})"
	VERBATIM
)

# A target of its own, so the file can be made without building the program: "cmake --build . --target embedded_webui".
# The cppcheck job needs it, because cppcheck stops if a source file does not exist.
add_custom_target(embedded_webui DEPENDS ${EMBEDDED_WEBUI_OUTPUT})
add_dependencies(libnzbget embedded_webui)

target_sources(libnzbget PRIVATE ${EMBEDDED_WEBUI_OUTPUT})
# The generated file is large and plain data: no precompiled header and no warnings are needed for it.
set_source_files_properties(${EMBEDDED_WEBUI_OUTPUT} PROPERTIES SKIP_PRECOMPILE_HEADERS ON)

message(STATUS "  EMBED WEBUI:       ${EMBED_WEBUI}")
