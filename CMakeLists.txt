cmake_minimum_required(VERSION 3.21...3.25)
project(joblet-root VERSION 0.1.0 LANGUAGES CXX)

# Capture top-level status before subdirectories call project(), which resets PROJECT_IS_TOP_LEVEL
set(JOBLET_IS_TOP_LEVEL ${PROJECT_IS_TOP_LEVEL})

option(JOBLET_BUILD_TESTS "Build the joblet unit tests" ${PROJECT_IS_TOP_LEVEL})
option(JOBLET_BUILD_EXAMPLES "Build the joblet examples" ${PROJECT_IS_TOP_LEVEL})
option(JOBLET_BUILD_DISPATCH "Build the joblet::dispatch multi-ISA target" ${PROJECT_IS_TOP_LEVEL})
option(JOBLET_INSTALL "Install joblet headers, libraries, and CMake package config" ${PROJECT_IS_TOP_LEVEL})

set(BUILD_CASCADE_STATS false CACHE BOOL "Count how far the work mask publishes and clears walk")
set(BUILD_EVICTION_STATS false CACHE BOOL "Count how many adds evict rather than spill")

if(PROJECT_IS_TOP_LEVEL)
	list(APPEND CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake")

	# We need C++20 for <bit> (std::countr_zero, std::popcount). make.py passes
	# -DCMAKE_CXX_STANDARD on the command line, which populates the cache before we get here and so
	# wins over these defaults. Configuring the tree directly (CLion and friends) hits these instead,
	# which is the only reason they exist. Consumer projects inherit cxx_std_20 from joblet::joblet.
	set(CMAKE_CXX_STANDARD 20 CACHE STRING "C++ standard to build against")
	set(CMAKE_CXX_STANDARD_REQUIRED ON CACHE BOOL "Fail to configure rather than silently falling back to an older C++ standard")

	set(CPU_INSTRUCTION_SET false CACHE STRING "CPU instruction set")
	set(IS_CROSS_COMPILING false CACHE BOOL "Whether or not we are cross-compiling")
	set(BUILD_BENCHMARK_EXE false CACHE BOOL "Enable the benchmark project")
	set(BUILD_WC_BENCH false CACHE BOOL "Add the Work Contracts head to head to the benchmark project")
	set(BUILD_TBB_BENCH false CACHE BOOL "Add the oneTBB head to head to the benchmark project")
	set(JOBLET_ISA_LEVEL "baseline" CACHE STRING "x86-64 instruction set level to build every target at: baseline, v2 or v3")
	set(JOBLET_ANDROID_ARCH "armv8-a" CACHE STRING "arm64 target to build every target of an Android build at: armv8-a, armv8.2-a+rcpc or armv9.2-a")
	set(JOBLET_SANITIZER "none" CACHE STRING "Runtime sanitizer to enable for every target: none, tsan, asan, or ubsan")

	if(CMAKE_CONFIGURATION_TYPES)
		set(CMAKE_CONFIGURATION_TYPES Debug Release)
		set(CMAKE_CONFIGURATION_TYPES "${CMAKE_CONFIGURATION_TYPES}" CACHE STRING "Reset the configurations to what we need" FORCE)
	endif()
endif()

if(PROJECT_IS_TOP_LEVEL OR JOBLET_BUILD_TESTS OR JOBLET_BUILD_EXAMPLES OR BUILD_BENCHMARK_EXE)
	include("${PROJECT_SOURCE_DIR}/cmake/CMakeUtils.cmake")
	include("${PROJECT_SOURCE_DIR}/cmake/CMakeCompiler.cmake")
	include("${PROJECT_SOURCE_DIR}/cmake/CMakePlatforms.cmake")
endif()

if(PROJECT_IS_TOP_LEVEL)
	# Grab all of our include files
	file(GLOB_RECURSE JOBLET_INCLUDE_FILES LIST_DIRECTORIES false
		${PROJECT_SOURCE_DIR}/includes/*.h
		${PROJECT_SOURCE_DIR}/docs/*.md
		${PROJECT_SOURCE_DIR}/cmake/*.cmake
		${PROJECT_SOURCE_DIR}/cmake/*.cmake.in
		${PROJECT_SOURCE_DIR}/tools/release_scripts/*.py
		${PROJECT_SOURCE_DIR}/tools/vs_visualizers/*.natvis
		)

	create_source_groups("${JOBLET_INCLUDE_FILES}" ${PROJECT_SOURCE_DIR})

	file(GLOB JOBLET_ROOT_FILES LIST_DIRECTORIES false
		${PROJECT_SOURCE_DIR}/*.md
		${PROJECT_SOURCE_DIR}/*.py)

	# Create a dummy target so they show up in the IDE
	add_custom_target(${PROJECT_NAME} SOURCES ${JOBLET_INCLUDE_FILES} ${JOBLET_ROOT_FILES})

	# The instruction set level and sanitizer go on this directory rather than on each target, so
	# that they reach the subprojects the benchmark adds below. Guarded by PROJECT_IS_TOP_LEVEL so
	# consuming joblet through add_subdirectory or FetchContent never modifies compile flags for
	# the parent project.
	setup_isa_level()
	setup_sanitizer()

	# make.py builds Android with the NDK's shared C++ runtime, and the device does not have it, so it
	# travels with the executables. make.py's adb commands run them with LD_LIBRARY_PATH set to their
	# directory, which is how the device finds it.
	if(PLATFORM_ANDROID AND NOT PLATFORM_ANDROID_GRADLE AND CMAKE_ANDROID_STL_TYPE STREQUAL "c++_shared")
		if(CMAKE_ANDROID_ARCH_ABI STREQUAL "armeabi-v7a")
			set(JOBLET_ANDROID_TRIPLE "arm-linux-androideabi")
		else()
			set(JOBLET_ANDROID_TRIPLE "aarch64-linux-android")
		endif()

		install(FILES "${CMAKE_SYSROOT}/usr/lib/${JOBLET_ANDROID_TRIPLE}/libc++_shared.so" DESTINATION bin)
	endif()
endif()

if(JOBLET_BUILD_TESTS OR JOBLET_BUILD_EXAMPLES)
	enable_testing()
endif()

# Core library target (joblet::joblet) and optional multi-ISA dispatch target (joblet::dispatch)
add_subdirectory("${PROJECT_SOURCE_DIR}/joblet")

if(JOBLET_BUILD_TESTS)
	add_subdirectory("${PROJECT_SOURCE_DIR}/tests")
endif()

# The examples are built by default when top-level. They need no submodule and cost a few small
# translation units, and building them keeps them from rotting: warnings are errors here, so an
# API change that an example did not follow fails the build.
#
# iOS is the exception. An example is a console program, and on iOS every executable is an app
# bundle that cannot run from the command line, so an example there could only show that it compiles.
if(JOBLET_BUILD_EXAMPLES AND NOT PLATFORM_IOS)
	add_subdirectory("${PROJECT_SOURCE_DIR}/examples")
endif()

# Google Benchmark drags in a fair amount of CMake of its own, so an ordinary build does not pay
# for it. Pass -bench to make.py to set this.
if(BUILD_BENCHMARK_EXE)
	add_subdirectory("${PROJECT_SOURCE_DIR}/bench")
endif()
