# The x86-64 instruction set level that every target here builds at.
#
# A default build targets baseline x86-64, which has no POPCNT. std::popcount then compiles to a
# twelve instruction sequence, and joblet_tree.impl.h holds four of those on live paths. The level is a
# switch and not a default because the library ships to machines nobody here has measured. What a
# benchmark document is measured at is that document's own declaration, and bench/regen.py holds the
# build to it.
#
# This calls add_compile_options at the directory that includes it, and it does not call
# target_compile_options. That is deliberate. oneTBB and Google Benchmark arrive through
# add_subdirectory and never see this tree's per target flags, so a target scoped level would build
# joblet at v3 and the oneTBB library at its own default. A table that compares the two would then
# carry a compiler difference that no column of it can show.
macro(setup_isa_level)
	if(JOBLET_ISA_LEVEL STREQUAL "baseline")
		# Baseline x86-64, and the level that runs everywhere. Nothing to add.
	elseif(NOT JOBLET_ISA_LEVEL STREQUAL "v2" AND NOT JOBLET_ISA_LEVEL STREQUAL "v3")
		message(FATAL_ERROR "JOBLET_ISA_LEVEL is '${JOBLET_ISA_LEVEL}', which is not baseline, v2 or v3")
	elseif(NOT CPU_INSTRUCTION_SET MATCHES "x64")
		# Refuse rather than quietly build baseline. These names are x86-64 only, and a build that
		# dropped the level looks exactly like the build the operator asked for.
		message(FATAL_ERROR "JOBLET_ISA_LEVEL ${JOBLET_ISA_LEVEL} is x64 only, but this build is ${CPU_INSTRUCTION_SET}")
	elseif(MSVC AND NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
		# MSVC's own frontend has two steps on x64 and neither one is v2: /arch:AVX overshoots that
		# level by the whole of AVX. Its <bit> also dispatches on __isa_available at run time, so an
		# MSVC baseline build already has the POPCNT instruction and pays a branch for it, where a
		# clang-cl baseline build has the software sequence. clang-cl takes the -march names below.
		if(JOBLET_ISA_LEVEL STREQUAL "v3")
			add_compile_options("/arch:AVX2")
		else()
			add_compile_options("/arch:AVX")
		endif()
	else()
		add_compile_options("-march=x86-64-${JOBLET_ISA_LEVEL}")
	endif()

	# The Android twin of the level above, and on the root for the same reason: a rival built for
	# another target would put a compiler difference into a table. armv8-a is the NDK default and adds
	# nothing. The other two put the LSE atomics inline, where the NDK otherwise calls a helper for
	# each one, and define __ARM_FEATURE_RCPC, which selects the acquire priority walk. See
	# docs/integration.md.
	if(PLATFORM_ANDROID AND NOT JOBLET_ANDROID_ARCH STREQUAL "armv8-a")
		if(NOT JOBLET_ANDROID_ARCH STREQUAL "armv8.2-a+rcpc" AND NOT JOBLET_ANDROID_ARCH STREQUAL "armv9.2-a")
			message(FATAL_ERROR "JOBLET_ANDROID_ARCH is '${JOBLET_ANDROID_ARCH}', which is not armv8-a, armv8.2-a+rcpc or armv9.2-a")
		endif()
		add_compile_options("-march=${JOBLET_ANDROID_ARCH}")
	endif()
endmacro()

# Runtime sanitizer flags applied to every target in a top-level build.
#
# Calls add_compile_options and add_link_options at the root directory so that all targets link
# with consistent sanitizer instrumentation. Never runs when joblet is consumed as a subdirectory.
macro(setup_sanitizer)
	if(NOT DEFINED JOBLET_SANITIZER OR JOBLET_SANITIZER STREQUAL "" OR JOBLET_SANITIZER STREQUAL "none")
		# No sanitizer enabled.
	elseif(NOT JOBLET_SANITIZER STREQUAL "tsan" AND NOT JOBLET_SANITIZER STREQUAL "asan" AND NOT JOBLET_SANITIZER STREQUAL "ubsan")
		message(FATAL_ERROR "JOBLET_SANITIZER is '${JOBLET_SANITIZER}', which is not none, tsan, asan, or ubsan")
	elseif(PLATFORM_ANDROID OR PLATFORM_IOS OR EMSCRIPTEN)
		message(FATAL_ERROR "JOBLET_SANITIZER ${JOBLET_SANITIZER} is not supported on this platform")
	elseif(MSVC AND NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
		if(JOBLET_SANITIZER STREQUAL "asan")
			add_compile_options("/fsanitize=address")
		else()
			message(FATAL_ERROR "JOBLET_SANITIZER ${JOBLET_SANITIZER} is not supported with MSVC")
		endif()
	else()
		if(WIN32 AND JOBLET_SANITIZER STREQUAL "tsan")
			message(FATAL_ERROR "JOBLET_SANITIZER tsan is not supported on Windows")
		elseif(JOBLET_SANITIZER STREQUAL "tsan")
			add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
			add_link_options(-fsanitize=thread)
		elseif(JOBLET_SANITIZER STREQUAL "asan")
			add_compile_options(-fsanitize=address -fno-omit-frame-pointer)
			add_link_options(-fsanitize=address)
		elseif(JOBLET_SANITIZER STREQUAL "ubsan")
			add_compile_options(-fsanitize=undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer)
			add_link_options(-fsanitize=undefined)
		endif()

		# Sanitizer instrumentation enlarges loop bodies and can stop #pragma clang loop unroll(full)
		# from unrolling under -Werror. Suppress that transform warning only for sanitizer builds.
		if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
			add_compile_options(-Wno-pass-failed)
		endif()
	endif()
endmacro()

macro(setup_default_compiler_flags _project_name)
	if(MSVC) # That's also clang-cl
		# Replace some default compiler switches and add new ones
		STRING(REPLACE "/GR" "" CMAKE_CXX_FLAGS ${CMAKE_CXX_FLAGS})			# Disable RTTI
		if(CMAKE_CXX_COMPILER_ID MATCHES "Clang" OR BUILD_BENCHMARK_EXE)
			STRING(REPLACE "/W3" "/W4" CMAKE_CXX_FLAGS ${CMAKE_CXX_FLAGS})			# Enable level 4 warnings
		else()
			if(MSVC_VERSION GREATER 1920)
				# VS2019 and above
				STRING(REPLACE "/W3" "/Wall" CMAKE_CXX_FLAGS ${CMAKE_CXX_FLAGS})	# Enable all warnings
			else()
				STRING(REPLACE "/W3" "/W4" CMAKE_CXX_FLAGS ${CMAKE_CXX_FLAGS})		# Enable level 4 warnings
			endif()
		endif()
		target_compile_options(${_project_name} PRIVATE /Zi)				# Add debug info
		target_compile_options(${_project_name} PRIVATE /Oi)				# Generate intrinsic functions
		target_compile_options(${_project_name} PRIVATE /WX)				# Treat warnings as errors

		if (CMAKE_CXX_COMPILER_ID MATCHES "MSVC" OR CMAKE_CXX_COMPILER_ID MATCHES "Clang") # no Intel
			target_compile_options(${_project_name} PRIVATE /MP)            # Enable parallel compilation
		endif ()

		if(MSVC_VERSION GREATER 1900)
			# VS2017 and above
			target_compile_options(${_project_name} PRIVATE /permissive-)
		endif()

		# Disable various warnings that are harmless
		target_compile_options(${_project_name} PRIVATE /wd4514)			# Unreferenced inline function removed
		target_compile_options(${_project_name} PRIVATE /wd4619)			# No warning with specified number
		target_compile_options(${_project_name} PRIVATE /wd4820)			# Padding added after data member
		target_compile_options(${_project_name} PRIVATE /wd4710)			# Function not inlined
		target_compile_options(${_project_name} PRIVATE /wd4711)			# Function selected for automatic inlining
		target_compile_options(${_project_name} PRIVATE /wd4738)			# Storing 32-bit float in memory leads to rounding (x86)
		target_compile_options(${_project_name} PRIVATE /wd4746)			# Volatile access
		target_compile_options(${_project_name} PRIVATE /wd5045)			# Spectre mitigation for memory load

		if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
			target_compile_options(${_project_name} PRIVATE -Wno-c++98-compat)				# No need to support C++98
			target_compile_options(${_project_name} PRIVATE -Wno-c++98-compat-pedantic)		# No need to support C++98
		endif()

		# Add linker flags
		set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} /DEBUG")
	else()
		# TODO: Handle OS X properly: https://stackoverflow.com/questions/5334095/cmake-multiarchitecture-compilation
		if(CPU_INSTRUCTION_SET MATCHES "x86")
			target_compile_options(${_project_name} PRIVATE "-m32")
			target_link_libraries(${_project_name} PRIVATE "-m32")
		elseif(CPU_INSTRUCTION_SET MATCHES "x64")
			target_compile_options(${_project_name} PRIVATE "-m64")
			target_link_libraries(${_project_name} PRIVATE "-m64")
		endif()

		target_compile_options(${_project_name} PRIVATE -Wall -Wextra)		# Enable all warnings
		target_compile_options(${_project_name} PRIVATE -Wshadow)			# Enable shadowing warnings
		target_compile_options(${_project_name} PRIVATE -Werror)			# Treat warnings as errors

		# Disable various warnings that are harmless
		if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
			target_compile_options(${_project_name} PRIVATE -Wno-c++98-compat)	# No need to support C++98
		elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU")
			if(CMAKE_CXX_COMPILER_VERSION VERSION_LESS 9)
				target_compile_options(${_project_name} PRIVATE -Wno-attributes)	# False positive with earlier versions of GCC
			endif()
		endif()

		target_compile_options(${_project_name} PRIVATE -g)					# Enable debug symbols
	endif()
endmacro()
