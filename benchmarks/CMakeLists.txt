set(BENCHMARKS_TARGET nntp_bench)

add_executable(${BENCHMARKS_TARGET} nntp_bench.cpp)
if(EXTERNAL_DEPS)
	add_dependencies(${BENCHMARKS_TARGET} ${EXTERNAL_DEPS})
endif()

target_link_libraries(${BENCHMARKS_TARGET} PRIVATE libnzbget)

apply_compiler_flags(${BENCHMARKS_TARGET})

target_precompile_headers(${BENCHMARKS_TARGET} REUSE_FROM libnzbget)

# Standalone: measures write strategies with no nzbget code, so it does not link libnzbget.
add_executable(disk_write_bench disk_write_bench.cpp)
apply_compiler_flags(disk_write_bench)
