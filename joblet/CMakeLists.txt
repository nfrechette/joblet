cmake_minimum_required(VERSION 3.21...3.25)
project(joblet VERSION 0.1.0 LANGUAGES CXX)

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

# The core library is header-only. Consumers link joblet::joblet to inherit C++20, include paths,
# and any diagnostic stat definitions.
add_library(joblet INTERFACE)
add_library(joblet::joblet ALIAS joblet)

target_compile_features(joblet INTERFACE cxx_std_20)

target_include_directories(joblet INTERFACE
	$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/../includes>
	$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)

# INTERFACE so that anything linking joblet sees the same declarations as every other user of it.
# The gate changes joblet_subtree_t's size and adds two members to joblet_tree_t, so two translation
# units of one program that disagreed about it would disagree about both.
if(BUILD_CASCADE_STATS)
	target_compile_definitions(joblet INTERFACE JOBLET_CASCADE_STATS)
endif()

# INTERFACE for the same reason: the gate adds a member to joblet_tree_t and a field to
# joblet_tree_stats_t. Off by default because the count is a read-modify-write on the eviction path,
# which bm_add_evict times. The tests build it in a variant of their own, see tests/main_generic.
if(BUILD_EVICTION_STATS)
	target_compile_definitions(joblet INTERFACE JOBLET_EVICTION_STATS)
endif()

if(JOBLET_IS_TOP_LEVEL)
	# Grab all of our source and documentation files
	file(GLOB_RECURSE ALL_MAIN_SOURCE_FILES LIST_DIRECTORIES false
		${PROJECT_SOURCE_DIR}/codegen/*.cpp
		${PROJECT_SOURCE_DIR}/../includes/*.h
		${PROJECT_SOURCE_DIR}/../docs/*.md)

	# Grab all root files
	file(GLOB ALL_ROOT_FILES LIST_DIRECTORIES false
		${PROJECT_SOURCE_DIR}/../*.md
		${PROJECT_SOURCE_DIR}/../*.py
		${PROJECT_SOURCE_DIR}/../.gitignore)

	create_source_groups("${ALL_MAIN_SOURCE_FILES}" ${PROJECT_SOURCE_DIR})

	# The one object the header-only tree has for standalone compilation and disassembly checks.
	# Nothing links it: it exists so that the whole tree compiles by itself in a translation unit
	# of its own, and so that its disassembly has an object file to read, see joblet_codegen.cpp
	# and CLAUDE.md.
	add_library(joblet_codegen OBJECT ${ALL_MAIN_SOURCE_FILES} ${ALL_ROOT_FILES})

	setup_default_compiler_flags(joblet_codegen)

	target_link_libraries(joblet_codegen PRIVATE joblet)

	# Register the automatic tail-call and frameless check on joblet_codegen through CTest.
	if(NOT IS_CROSS_COMPILING AND (JOBLET_BUILD_TESTS OR JOBLET_BUILD_EXAMPLES))
		set(_joblet_disasm_tool_type "")
		set(_joblet_disasm_tool "")
		set(_joblet_cxxfilt_tool "")

		if(APPLE)
			find_program(_joblet_otool_program otool)
			find_program(_joblet_cxxfilt_program c++filt)
			if(_joblet_otool_program AND _joblet_cxxfilt_program)
				set(_joblet_disasm_tool "${_joblet_otool_program}")
				set(_joblet_cxxfilt_tool "${_joblet_cxxfilt_program}")
				set(_joblet_disasm_tool_type "OTOOL")
			else()
				find_program(_joblet_objdump_program NAMES llvm-objdump objdump)
				if(_joblet_objdump_program)
					set(_joblet_disasm_tool "${_joblet_objdump_program}")
					set(_joblet_disasm_tool_type "OBJDUMP")
				endif()
			endif()
		elseif(MSVC)
			get_filename_component(_joblet_codegen_compiler_dir "${CMAKE_CXX_COMPILER}" DIRECTORY)
			find_program(_joblet_objdump_program llvm-objdump HINTS "${_joblet_codegen_compiler_dir}")
			if(_joblet_objdump_program)
				set(_joblet_disasm_tool "${_joblet_objdump_program}")
				set(_joblet_disasm_tool_type "OBJDUMP")
			endif()
		else()
			find_program(_joblet_objdump_program NAMES llvm-objdump llvm-objdump-23 llvm-objdump-22 llvm-objdump-21 llvm-objdump-20 llvm-objdump-19 llvm-objdump-18 objdump)
			if(_joblet_objdump_program)
				set(_joblet_disasm_tool "${_joblet_objdump_program}")
				set(_joblet_disasm_tool_type "OBJDUMP")
			endif()
		endif()

		if(_joblet_disasm_tool AND _joblet_disasm_tool_type)
			add_test(NAME joblet_codegen_tail_calls
				COMMAND "${CMAKE_COMMAND}"
					"-DTOOL_TYPE=${_joblet_disasm_tool_type}"
					"-DTOOL=${_joblet_disasm_tool}"
					"-DCXXFILT=${_joblet_cxxfilt_tool}"
					"-DCONFIG=$<CONFIG>"
					"-DCOMPILER_ID=${CMAKE_CXX_COMPILER_ID}"
					"-DSANITIZER=${JOBLET_SANITIZER}"
					"-DARCH=${CPU_INSTRUCTION_SET}"
					"-DOBJECTS=$<TARGET_OBJECTS:joblet_codegen>"
					-P "${PROJECT_SOURCE_DIR}/../cmake/check_codegen_tail_calls.cmake")
		elseif(NOT (MSVC AND NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang"))
			message(WARNING "No otool or llvm-objdump tool found to register joblet_codegen_tail_calls test")
		endif()
	endif()
endif()

# Optional multi-ISA runtime dispatch target (joblet::dispatch).
# Compiles the 4-priority tree twice into separate object libraries with distinct ISA flags
# (armv8-a with armv8.2-a+rcpc on Android arm64; baseline with v3 on x86-64), archives both with
# load-time CPU feature selection, and verifies after each build that the fast object leaks no
# weak or COMDAT code symbols.
if(JOBLET_BUILD_DISPATCH)
	add_library(joblet_dispatch_portable OBJECT
		"${PROJECT_SOURCE_DIR}/dispatch/dispatch_portable.cpp"
	)
	add_library(joblet_dispatch_fast OBJECT
		"${PROJECT_SOURCE_DIR}/dispatch/dispatch_fast.cpp"
	)

	add_library(joblet_dispatch STATIC
		"${PROJECT_SOURCE_DIR}/dispatch/dispatch_select.cpp"
		"${PROJECT_SOURCE_DIR}/dispatch/dispatch_internal.h"
		$<TARGET_OBJECTS:joblet_dispatch_portable>
		$<TARGET_OBJECTS:joblet_dispatch_fast>
	)
	add_library(joblet::dispatch ALIAS joblet_dispatch)
	set_target_properties(joblet_dispatch PROPERTIES EXPORT_NAME dispatch)

	# Position-independent code so joblet::dispatch links into shared libraries (e.g. Android .so)
	set_target_properties(joblet_dispatch_portable joblet_dispatch_fast joblet_dispatch PROPERTIES
		POSITION_INDEPENDENT_CODE ON
	)

	target_link_libraries(joblet_dispatch_portable PRIVATE joblet)
	target_link_libraries(joblet_dispatch_fast PRIVATE joblet)
	target_link_libraries(joblet_dispatch PUBLIC joblet)

	if(JOBLET_IS_TOP_LEVEL)
		foreach(_dispatch_target joblet_dispatch_portable joblet_dispatch_fast joblet_dispatch)
			setup_default_compiler_flags(${_dispatch_target})
			if(MSVC)
				if(CPU_INSTRUCTION_SET MATCHES "arm64" OR CMAKE_CXX_COMPILER_ID MATCHES "Clang")
					target_compile_options(${_dispatch_target} PRIVATE /EHsc)
				endif()
			endif()
		endforeach()
	endif()

	# Detect Android arm64 without relying on top-level make.py variables
	set(_joblet_is_android_arm64 FALSE)
	if(ANDROID AND (CMAKE_ANDROID_ARCH_ABI STREQUAL "arm64-v8a"
		OR ANDROID_ABI STREQUAL "arm64-v8a"
		OR CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$"))
		set(_joblet_is_android_arm64 TRUE)
	endif()

	set(_joblet_android_arch_is_default TRUE)
	if(JOBLET_IS_TOP_LEVEL AND DEFINED JOBLET_ANDROID_ARCH AND NOT JOBLET_ANDROID_ARCH STREQUAL "armv8-a")
		set(_joblet_android_arch_is_default FALSE)
	endif()

	# Detect single-architecture x86-64 builds across Linux, macOS, and Windows
	set(_joblet_is_x86_64 FALSE)
	if(NOT ANDROID AND NOT PLATFORM_IOS AND NOT EMSCRIPTEN AND CMAKE_SIZEOF_VOID_P EQUAL 8)
		if(APPLE AND CMAKE_OSX_ARCHITECTURES)
			# Multi-architecture universal builds cannot take x86-64-only flags
			if(CMAKE_OSX_ARCHITECTURES STREQUAL "x86_64")
				set(_joblet_is_x86_64 TRUE)
			endif()
		elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$"
			AND NOT CMAKE_GENERATOR_PLATFORM MATCHES "^(ARM64|ARM64EC|arm64|arm64ec)$"
			AND NOT CPU_INSTRUCTION_SET MATCHES "^(arm64|arm64ec|x86|armv7|wasm)$")
			set(_joblet_is_x86_64 TRUE)
		endif()
	endif()

	set(_joblet_x86_isa_is_v3 FALSE)
	if(JOBLET_IS_TOP_LEVEL AND DEFINED JOBLET_ISA_LEVEL AND JOBLET_ISA_LEVEL STREQUAL "v3")
		set(_joblet_x86_isa_is_v3 TRUE)
	endif()

	# Only pass fast ISA flags in optimized configurations. Unoptimized builds do not inline
	# standard-library helpers (such as <atomic>), which would leak weak symbols with fast
	# instructions into the link.
	set(_joblet_opt_config "$<OR:$<CONFIG:Release>,$<CONFIG:RelWithDebInfo>,$<CONFIG:MinSizeRel>>")
	set(_joblet_dispatch_multi_isa FALSE)

	if(_joblet_is_android_arm64 AND _joblet_android_arch_is_default)
		set(_joblet_dispatch_multi_isa TRUE)
		target_compile_options(joblet_dispatch_portable PRIVATE -march=armv8-a -mno-outline-atomics)
		target_compile_options(joblet_dispatch_fast PRIVATE $<${_joblet_opt_config}:-march=armv8.2-a+rcpc>)
	elseif(_joblet_is_x86_64 AND NOT _joblet_x86_isa_is_v3)
		set(_joblet_dispatch_multi_isa TRUE)
		if(MSVC AND NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
			# MSVC default x64 target is baseline SSE2; /arch:AVX2 enables POPCNT, BMI1, BMI2, AVX2
			target_compile_options(joblet_dispatch_fast PRIVATE $<${_joblet_opt_config}:/arch:AVX2>)
		else()
			target_compile_options(joblet_dispatch_portable PRIVATE -march=x86-64)
			target_compile_options(joblet_dispatch_fast PRIVATE $<${_joblet_opt_config}:-march=x86-64-v3>)
		endif()
	endif()

	# Locate a symbol inspection tool and run the automatic weak-symbol check after each build
	set(_joblet_symbol_tool_type "")
	set(_joblet_symbol_tool "")

	if(APPLE)
		if(CMAKE_NM)
			set(_joblet_symbol_tool "${CMAKE_NM}")
		else()
			find_program(_joblet_nm_program nm)
			if(_joblet_nm_program)
				set(_joblet_symbol_tool "${_joblet_nm_program}")
			endif()
		endif()
		if(_joblet_symbol_tool)
			set(_joblet_symbol_tool_type "NM_MACHO")
		endif()
	elseif(MSVC)
		get_filename_component(_joblet_compiler_dir "${CMAKE_CXX_COMPILER}" DIRECTORY)
		find_program(_joblet_dumpbin_program dumpbin HINTS "${_joblet_compiler_dir}")
		if(_joblet_dumpbin_program)
			set(_joblet_symbol_tool "${_joblet_dumpbin_program}")
			set(_joblet_symbol_tool_type "DUMPBIN")
		else()
			find_program(_joblet_llvm_nm_program llvm-nm HINTS "${_joblet_compiler_dir}")
			if(_joblet_llvm_nm_program)
				set(_joblet_symbol_tool "${_joblet_llvm_nm_program}")
				set(_joblet_symbol_tool_type "NM_ELF")
			endif()
		endif()
	else()
		if(CMAKE_NM)
			set(_joblet_symbol_tool "${CMAKE_NM}")
		else()
			find_program(_joblet_nm_program NAMES llvm-nm nm)
			if(_joblet_nm_program)
				set(_joblet_symbol_tool "${_joblet_nm_program}")
			endif()
		endif()
		if(_joblet_symbol_tool)
			set(_joblet_symbol_tool_type "NM_ELF")
		endif()
	endif()

	if(_joblet_symbol_tool AND _joblet_symbol_tool_type)
		add_custom_command(TARGET joblet_dispatch POST_BUILD
			COMMAND "${CMAKE_COMMAND}"
				"-DTOOL_TYPE=${_joblet_symbol_tool_type}"
				"-DTOOL=${_joblet_symbol_tool}"
				"-DCONFIG=$<CONFIG>"
				"-DFAST_OBJECTS=$<TARGET_OBJECTS:joblet_dispatch_fast>"
				-P "${PROJECT_SOURCE_DIR}/../cmake/check_dispatch_symbols.cmake"
			COMMENT "Checking joblet::dispatch fast ISA object for leaked weak symbols"
			VERBATIM)
	elseif(_joblet_dispatch_multi_isa)
		message(WARNING "joblet::dispatch built in multi-ISA mode, but no nm or dumpbin tool was found to verify weak symbols")
	endif()
endif()

# Install and export rules for find_package(joblet)
if(JOBLET_INSTALL)
	install(DIRECTORY "${PROJECT_SOURCE_DIR}/../includes/joblet"
		DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}"
	)

	install(TARGETS joblet
		EXPORT jobletTargets
	)

	if(JOBLET_BUILD_DISPATCH)
		install(TARGETS joblet_dispatch
			EXPORT jobletTargets
			ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
			LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
			RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
		)
	endif()

	set(_joblet_cmake_install_dir "${CMAKE_INSTALL_LIBDIR}/cmake/joblet")

	install(EXPORT jobletTargets
		FILE jobletTargets.cmake
		NAMESPACE joblet::
		DESTINATION "${_joblet_cmake_install_dir}"
	)

	configure_package_config_file(
		"${PROJECT_SOURCE_DIR}/../cmake/jobletConfig.cmake.in"
		"${CMAKE_CURRENT_BINARY_DIR}/jobletConfig.cmake"
		INSTALL_DESTINATION "${_joblet_cmake_install_dir}"
	)

	set(_joblet_version_arch_independent "")
	if(NOT JOBLET_BUILD_DISPATCH)
		set(_joblet_version_arch_independent ARCH_INDEPENDENT)
	endif()

	write_basic_package_version_file(
		"${CMAKE_CURRENT_BINARY_DIR}/jobletConfigVersion.cmake"
		VERSION "${PROJECT_VERSION}"
		COMPATIBILITY SameMajorVersion
		${_joblet_version_arch_independent}
	)

	install(FILES
		"${CMAKE_CURRENT_BINARY_DIR}/jobletConfig.cmake"
		"${CMAKE_CURRENT_BINARY_DIR}/jobletConfigVersion.cmake"
		DESTINATION "${_joblet_cmake_install_dir}"
	)
endif()
