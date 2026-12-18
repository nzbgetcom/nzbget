include(FetchContent)

if(NOT BUILD_DEPS_FROM_SOURCE)
	# Local development: try system libxml2 first
	find_package(LibXml2 QUIET)
	if(LibXml2_FOUND)
		message(STATUS "Using system libxml2 (found via find_package)")
		list(APPEND EXTERNAL_DEPS LibXml2::LibXml2)
		set(LIBXML2_FROM_SYSTEM 1)
	endif()
endif()

if(NOT LIBXML2_FROM_SYSTEM)
	message(STATUS "Building libxml2 ${LIBXML2_VERSION} via FetchContent")

	# The version and its hash change together.
	set(LIBXML2_VERSION 2.15.4)
	set(LIBXML2_SHA256 a569ee9c59eabb197a0d5047046d757ee14c86fb2d4a734555b633cb5584ad25)

	# Configure libxml2 options before populating
	set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)

	# Minimal footprint: nzbget uses only the pull SAX parser (xmlSAXUserParseFile),
	# predefined entities, and the tree/output API for XML-RPC responses.
	# ISO8859X stays ON: with ICONV off it is the only path for legacy-encoded NZB/RSS files.
	foreach(_opt ICONV PYTHON ZLIB PROGRAMS TESTS MODULES
		C14N CATALOG DEBUG HTML SCHEMAS SCHEMATRON XPATH XPTR XINCLUDE
		WRITER PATTERN READER REGEXPS PUSH VALID)
		set(LIBXML2_WITH_${_opt} OFF CACHE BOOL "" FORCE)
	endforeach()

	# Disable getentropy: musl getentropy() uses sys_getrandom which returns ENOSYS (error 38)
	# on Linux kernels < 3.17, and Android API < 28 lacks the header declaration. Forcing the
	# declaration check off selects libxml2's portable PRNG seed. Trade-off: weaker hash seed.
	set(HAVE_DECL_GETENTROPY OFF CACHE BOOL "" FORCE)

	# Disable system libxml2 lookup to force using FetchContent
	set(LibXml2_DIR "" CACHE PATH "" FORCE)

	# EXCLUDE_FROM_ALL: keep libxml2 install rules out of the nzbget install,
	# while still generating deps/libxml2-build/cmake_install.cmake so that the
	# parent install script can include it unconditionally.
	FetchContent_Declare(
		libxml2
		URL "https://gitlab.gnome.org/GNOME/libxml2/-/archive/v${LIBXML2_VERSION}/libxml2-v${LIBXML2_VERSION}.tar.gz"
		URL_HASH SHA256=${LIBXML2_SHA256}
		EXCLUDE_FROM_ALL
	)

	# Enable C extensions (GNU extensions, e.g. -std=gnu17) for libxml2
	# libxml2 relies on POSIX/Linux extensions (getentropy, fileno, etc.)
	# which strict ISO C (-std=c17 from root CMAKE_C_EXTENSIONS=OFF) hides in musl/glibc.
	set(_PREV_CMAKE_C_EXTENSIONS ${CMAKE_C_EXTENSIONS})
	set(CMAKE_C_EXTENSIONS ON)

	FetchContent_MakeAvailable(libxml2)

	set(CMAKE_C_EXTENSIONS ${_PREV_CMAKE_C_EXTENSIONS})

	if(TARGET LibXml2)
		set_target_properties(LibXml2 PROPERTIES C_EXTENSIONS ON)
	endif()

	# Disable CRT deprecation warnings (e.g. strncpy) and strictness errors under MSVC
	if(MSVC AND TARGET LibXml2)
		target_compile_definitions(LibXml2 PRIVATE _CRT_SECURE_NO_WARNINGS)
		target_compile_options(LibXml2 PRIVATE /sdl- /wd4701 /wd4703)
		set_target_properties(LibXml2 PROPERTIES
			MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
		)
	endif()

	# libxml2's CMake provides target 'LibXml2' (static when BUILD_SHARED_LIBS=OFF)
	# Ensure LibXml2::LibXml2 imported target / alias exists
	if(TARGET LibXml2 AND NOT TARGET LibXml2::LibXml2)
		add_library(LibXml2::LibXml2 ALIAS LibXml2)
	endif()
	list(APPEND EXTERNAL_DEPS LibXml2::LibXml2)
endif()
