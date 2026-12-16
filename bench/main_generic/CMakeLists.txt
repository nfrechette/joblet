project(joblet_bench CXX)

# Force these Google Benchmark options before add_subdirectory so their defaults do not apply:
#  * TESTING registers googletest targets in our ctest suite.
#  * INSTALL copies Google Benchmark headers and libraries into our build directory.
#  * WERROR fails because Google Benchmark v1.6.1 predates our compilers.
set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "No need to run benchmark's tests" FORCE)
set(BENCHMARK_ENABLE_INSTALL OFF CACHE BOOL "We only consume benchmark, we do not ship it" FORCE)
set(BENCHMARK_ENABLE_WERROR OFF CACHE BOOL "Benchmark is older than our compilers" FORCE)
add_subdirectory("${PROJECT_SOURCE_DIR}/../../external/benchmark" google_benchmark)

include_directories("${PROJECT_SOURCE_DIR}/../../external/benchmark/include")
include_directories("${PROJECT_SOURCE_DIR}/../sources")

file(GLOB_RECURSE ALL_BENCH_SOURCE_FILES LIST_DIRECTORIES false
	${PROJECT_SOURCE_DIR}/../sources/*.h
	${PROJECT_SOURCE_DIR}/../sources/*.cpp)

create_source_groups("${ALL_BENCH_SOURCE_FILES}" ${PROJECT_SOURCE_DIR}/..)

file(GLOB_RECURSE ALL_MAIN_SOURCE_FILES LIST_DIRECTORIES false
	${PROJECT_SOURCE_DIR}/*.cpp)

create_source_groups("${ALL_MAIN_SOURCE_FILES}" ${PROJECT_SOURCE_DIR})

add_executable(${PROJECT_NAME} ${ALL_BENCH_SOURCE_FILES} ${ALL_MAIN_SOURCE_FILES})

setup_default_compiler_flags(${PROJECT_NAME})

if(MSVC)
	if(CPU_INSTRUCTION_SET MATCHES "arm64" OR CMAKE_CXX_COMPILER_ID MATCHES "Clang")
		# ARM targets and clang-cl disable C++ exceptions by default; enable them here.
		target_compile_options(${PROJECT_NAME} PRIVATE /EHsc)
	endif()
endif()

# Work Contracts comparison arm. The library consists of headers and one translation unit, so this
# target compiles it directly instead of as a subproject. Without the define, bench_work_contract.cpp
# compiles to an empty translation unit.
if(BUILD_WC_BENCH)
	set(WORK_CONTRACT_DIR "${PROJECT_SOURCE_DIR}/../../external/work_contract")
	set(BUILDINGCPP_INCLUDE_DIR "${PROJECT_SOURCE_DIR}/../../external/buildingcpp_include")

	if(NOT EXISTS "${WORK_CONTRACT_DIR}/src/library/work_contract/work_contract_group.h")
		message(FATAL_ERROR "-compare_wc needs the submodules: git submodule update --init external/work_contract external/buildingcpp_include")
	endif()

	# signal_tree.h defines out-of-line member function templates that differ only by a requires-clause
	# (leaf vs branch). MSVC fails with C2244 because it cannot match those definitions to the in-class
	# declaration. Keep the submodule unmodified so the results stay reproducible, and reject MSVC here.
	#
	# Check the compiler frontend, not the platform. CMake sets MSVC for clang-cl as well, and clang-cl
	# compiles this arm on Windows without error.
	if(MSVC AND NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
		message(FATAL_ERROR "-compare_wc does not build under MSVC: work_contract/src/library/signal_tree/signal_tree.h's out-of-line, requires-clause-differentiated member function templates hit C2244 under MSVC's template matching. Build with clang or gcc for the Work Contracts arm.")
	endif()

	# Mark external include directories as SYSTEM so our -Wshadow -Werror flags do not apply to them.
	target_include_directories(${PROJECT_NAME} SYSTEM PRIVATE "${WORK_CONTRACT_DIR}/src" "${BUILDINGCPP_INCLUDE_DIR}/src")
	target_sources(${PROJECT_NAME} PRIVATE "${WORK_CONTRACT_DIR}/src/library/work_contract/work_contract_this.cpp")
	target_compile_definitions(${PROJECT_NAME} PRIVATE JOBLET_BENCH_COMPARE_WC)

	# Disable compiler warnings on external Work Contracts sources.
	set_source_files_properties("${WORK_CONTRACT_DIR}/src/library/work_contract/work_contract_this.cpp"
		PROPERTIES COMPILE_OPTIONS "-w")

	# Build the Work Contracts benchmark driver so we can regenerate its multi-thread row in
	# docs/benchmark.md.
	#
	# The driver depends only on Linux set_cpu_affinity outside the standard library. Platform shims
	# supply that function without changes to the submodule. This target keeps each shim in the build.
	if(EXISTS "${WORK_CONTRACT_DIR}/src/executable/benchmark/main.cpp")
		add_executable(wc_ref
			"${WORK_CONTRACT_DIR}/src/executable/benchmark/main.cpp"
			"${WORK_CONTRACT_DIR}/src/library/work_contract/work_contract_this.cpp")

		target_include_directories(wc_ref SYSTEM PRIVATE
			"${WORK_CONTRACT_DIR}/src" "${BUILDINGCPP_INCLUDE_DIR}/src")

		# Disable compiler warnings on external sources and set the C++ standard explicitly, because
		# this target does not call setup_default_compiler_flags.
		target_compile_options(wc_ref PRIVATE -w)
		set_target_properties(wc_ref PROPERTIES CXX_STANDARD ${CMAKE_CXX_STANDARD} CXX_STANDARD_REQUIRED ON)

		if(MSVC)
			# Windows lacks <sched.h> and <pthread.h>, so a forced header cannot prevent include errors.
			# bench/wc_driver_shim_win/ provides stub headers on this target's include path and pins
			# threads with bench/sources/bench_windows_topology.h so both sides use the same cores.
			# Enable /EHsc because clang-cl disables exceptions by default and the driver uses the STL.
			target_include_directories(wc_ref PRIVATE
				"${PROJECT_SOURCE_DIR}/../wc_driver_shim_win" "${PROJECT_SOURCE_DIR}/../sources")
			target_compile_options(wc_ref PRIVATE /EHsc)
		elseif(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
			# Linux already provides pthread_setaffinity_np. macOS has the headers but lacks the call, so
			# a forced header stubs it. Android adds the call only in API 36, so the same forced header
			# pins threads in the order from bench/sources/bench_android_topology.h.
			target_compile_options(wc_ref PRIVATE -include "${PROJECT_SOURCE_DIR}/../wc_driver_shim.h")
			if(PLATFORM_ANDROID)
				target_include_directories(wc_ref PRIVATE "${PROJECT_SOURCE_DIR}/../sources")
			endif()
		endif()

		install(TARGETS wc_ref RUNTIME DESTINATION bin)
	endif()
endif()

# oneTBB comparison arm. oneTBB is a CMake project, so this file configures it as a subproject.
# Without the define, bench_tbb_queue.cpp and bench_tbb_task.cpp compile to empty translation units.
if(BUILD_TBB_BENCH)
	set(ONETBB_DIR "${PROJECT_SOURCE_DIR}/../../external/onetbb")

	if(NOT EXISTS "${ONETBB_DIR}/include/oneapi/tbb.h")
		message(FATAL_ERROR "-compare_tbb needs the submodule: git submodule update --init external/onetbb")
	endif()

	# Force these oneTBB options before add_subdirectory so their defaults do not apply:
	#  * TEST registers oneTBB tests in our ctest suite.
	#  * STRICT enables warnings as errors on external code.
	#  * INSTALL copies oneTBB headers, libraries, and CMake files into our build directory.
	#  * MALLOC builds an allocator that this suite does not use.
	# Keep BUILD_SHARED_LIBS at its default. A static oneTBB build disables TBB_ENABLE_IPO, which
	# would measure a less optimized library than normal callers link.
	set(TBB_TEST OFF CACHE BOOL "No need to run oneTBB's tests" FORCE)
	set(TBB_EXAMPLES OFF CACHE BOOL "We only consume oneTBB, we do not ship its examples" FORCE)
	set(TBB_STRICT OFF CACHE BOOL "oneTBB is not ours to make warning clean" FORCE)
	set(TBB_INSTALL OFF CACHE BOOL "We only consume oneTBB, we do not ship it" FORCE)
	set(TBBMALLOC_BUILD OFF CACHE BOOL "Nothing here uses their allocator" FORCE)
	add_subdirectory("${ONETBB_DIR}" onetbb EXCLUDE_FROM_ALL)

	# Mark the oneTBB include directory as SYSTEM because TBB::tbb exports it as a normal include path
	# and we build with -Werror.
	target_include_directories(${PROJECT_NAME} SYSTEM PRIVATE "${ONETBB_DIR}/include")
	target_link_libraries(${PROJECT_NAME} PRIVATE TBB::tbb)
	target_compile_definitions(${PROJECT_NAME} PRIVATE JOBLET_BENCH_COMPARE_TBB)

	# Install the shared library next to the executable in build/bin. Use @loader_path so the pair
	# runs if the build directory moves. Also keep the oneTBB build directory so the binary in the
	# build tree runs from an IDE.
	#
	# Set BUILD_WITH_INSTALL_RPATH so one rpath list serves both locations and CMake does not rewrite
	# the binary at install time. Otherwise install_name_tool fails when it tries to add a path that
	# the binary already contains.
	install(FILES $<TARGET_FILE:TBB::tbb> DESTINATION bin)
	set_target_properties(${PROJECT_NAME} PROPERTIES
		BUILD_WITH_INSTALL_RPATH TRUE
		INSTALL_RPATH "@loader_path;$<TARGET_FILE_DIR:TBB::tbb>")
endif()

# Raw CPU counter benchmarks. On Apple silicon, this target binds the private kperf and kperfdata
# frameworks from the dyld shared cache with dlsym at run time. On Android, it reads Arm architected
# events through perf_event_open without root. Without the define, bench_counters.cpp compiles to an
# empty translation unit.
#
# Reject other platforms with a hard error because bench_counters.h names CPU-specific events.
if(BUILD_COUNTER_BENCH)
	if(NOT APPLE AND NOT PLATFORM_ANDROID)
		message(FATAL_ERROR "-counters is Apple silicon and Android only, it reads the CPU's counters through kperf or perf_event_open")
	endif()

	target_compile_definitions(${PROJECT_NAME} PRIVATE JOBLET_BENCH_COUNTERS)
endif()

target_link_libraries(${PROJECT_NAME} PRIVATE joblet benchmark)

install(TARGETS ${PROJECT_NAME} RUNTIME DESTINATION bin)
