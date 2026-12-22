project(joblet_unit_tests CXX)

include_directories("${PROJECT_SOURCE_DIR}/../../external/catch2/single_include")
include_directories("${PROJECT_SOURCE_DIR}/../sources")

# Grab all of our test source files
file(GLOB_RECURSE ALL_TEST_SOURCE_FILES LIST_DIRECTORIES false
	${PROJECT_SOURCE_DIR}/../sources/*.h
	${PROJECT_SOURCE_DIR}/../sources/*.cpp)

# test_joblet_dispatch links joblet::dispatch, which is built once with the default settings and
# without per-variant macros (such as JOBLET_EVICTION_STATS that change joblet_tree_stats_t size).
# Exclude it from the setting variants and add it only to the primary suite when dispatch is enabled.
set(DISPATCH_TEST_SOURCE_FILE "${PROJECT_SOURCE_DIR}/../sources/test_joblet_dispatch.cpp")
list(REMOVE_ITEM ALL_TEST_SOURCE_FILES "${DISPATCH_TEST_SOURCE_FILE}")

create_source_groups("${ALL_TEST_SOURCE_FILES}" ${PROJECT_SOURCE_DIR}/..)

# Grab all of our main source files
file(GLOB_RECURSE ALL_MAIN_SOURCE_FILES LIST_DIRECTORIES false
	${PROJECT_SOURCE_DIR}/*.cpp)

create_source_groups("${ALL_MAIN_SOURCE_FILES}" ${PROJECT_SOURCE_DIR})

# Compile the Catch2 runner entry point once and link it into the primary suite and every variant.
# main.cpp includes only Catch2 and reads no joblet header or JOBLET_TEST_* macro.
set(UNIT_TESTS_MAIN_TARGET "${PROJECT_NAME}_main")
add_library(${UNIT_TESTS_MAIN_TARGET} OBJECT ${ALL_MAIN_SOURCE_FILES})
setup_default_compiler_flags(${UNIT_TESTS_MAIN_TARGET})
target_compile_features(${UNIT_TESTS_MAIN_TARGET} PRIVATE cxx_std_20)

if(MSVC)
	if(CPU_INSTRUCTION_SET MATCHES "arm64" OR CMAKE_CXX_COMPILER_ID MATCHES "Clang")
		# Exceptions are not enabled by default for ARM targets and clang-cl, enable them
		target_compile_options(${UNIT_TESTS_MAIN_TARGET} PRIVATE /EHsc)
	endif()
endif()

add_executable(${PROJECT_NAME} ${ALL_TEST_SOURCE_FILES} $<TARGET_OBJECTS:${UNIT_TESTS_MAIN_TARGET}>)

if(TARGET joblet::dispatch)
	target_sources(${PROJECT_NAME} PRIVATE "${DISPATCH_TEST_SOURCE_FILE}")
	target_link_libraries(${PROJECT_NAME} PRIVATE joblet::dispatch)
endif()

if(NOT IS_CROSS_COMPILING)
	# Don't attempt to detect unit tests if we are cross-compiling
	list(APPEND CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/../../external/catch2/contrib")
	include(CTest)
	include(Catch)
	catch_discover_tests(${PROJECT_NAME})
endif()

setup_default_compiler_flags(${PROJECT_NAME})

if(PLATFORM_ANDROID)
	# On Android, Catch2 writes its debug output with __android_log_write
	target_link_libraries(${PROJECT_NAME} PRIVATE log)
endif()

if(MSVC)
	if(CPU_INSTRUCTION_SET MATCHES "arm64" OR CMAKE_CXX_COMPILER_ID MATCHES "Clang")
		# Exceptions are not enabled by default for ARM targets and clang-cl, enable them
		target_compile_options(${PROJECT_NAME} PRIVATE /EHsc)
	endif()
endif()

target_link_libraries(${PROJECT_NAME} PRIVATE joblet)
target_compile_definitions(${PROJECT_NAME} PRIVATE JOBLET_ON_ASSERT_ABORT)

install(TARGETS ${PROJECT_NAME} RUNTIME DESTINATION bin)

# Build each variant of the library (as determined by compilation flags) as a standalone test executable
# This ensures that they always compile and that unit tests still pass correctly with them
function(add_joblet_test_variant _variant_name)
	set(_variant_target "${PROJECT_NAME}_${_variant_name}")

	add_executable(${_variant_target}
		${ALL_TEST_SOURCE_FILES} $<TARGET_OBJECTS:${UNIT_TESTS_MAIN_TARGET}>)

	# The library is header only, so this link brings the include path and nothing else. The variant
	# compiles the tree into its own translation units. The settings are part of the type of the tree,
	# so a variant would not break the one definition rule by sharing an object with the ordinary suite.
	# It is a separate executable for another reason: the settings come from the JOBLET_TEST_<SETTING>
	# definitions below, which test_utils.h reads into one settings type for the whole suite, and one
	# executable holds one such type.
	target_link_libraries(${_variant_target} PRIVATE joblet)

	target_compile_definitions(${_variant_target} PRIVATE JOBLET_ON_ASSERT_ABORT ${ARGN})

	setup_default_compiler_flags(${_variant_target})

	if(PLATFORM_ANDROID)
		target_link_libraries(${_variant_target} PRIVATE log)
	endif()

	if(MSVC)
		if(CPU_INSTRUCTION_SET MATCHES "arm64" OR CMAKE_CXX_COMPILER_ID MATCHES "Clang")
			# Exceptions are not enabled by default for ARM targets and clang-cl, enable them
			target_compile_options(${_variant_target} PRIVATE /EHsc)
		endif()
	endif()

	if(NOT IS_CROSS_COMPILING)
		# One ctest entry that runs the whole variant, rather than one per test case as the ordinary
		# suite has. A variant answers one question -- does this side still build and still pass --
		# and 64 more entries each would bury the suite's own. Note that -tests_matching
		# 'joblet_unit_tests_' selects exactly these nine.
		add_test(NAME ${_variant_target} COMMAND ${_variant_target})
	endif()

	install(TARGETS ${_variant_target} RUNTIME DESTINATION bin)
endfunction()

# These variants build every line the seven settings guard, on any platform, and none of them asks
# which value this platform defaults to: that logic lives in joblet_tree_settings.h and a copy of it
# here would drift. Each passes one JOBLET_TEST_<SETTING> definition, which test_utils.h turns into
# the settings of the tree that the suite works with. A setting without a definition keeps its default.
# One of the two cache state variants therefore repeats the ordinary build, which is what not keeping
# that copy costs. The fourth combination of the two cache settings, the release cache off with the
# other cache state, adds no line to these -- with the release cache off, the only code the state
# setting still guards is the add's own publish, and both of the state variants build it.
#
# The deferred clear takes a variant of its own rather than riding on one of the others, the eager
# clear being a path no other setting reaches: it is the branch the stranding stress tests are sized
# against, so a build where nothing takes it would leave that side unguarded.
#
# The unsplit drain takes one too. It is a second copy of the whole drain, the reservation and the
# clear of an emptied leaf included, and no other setting builds it.
#
# The priority walk takes two, one for each value, because its default is per platform as the cache
# state's is, and for the same reason neither variant asks which side this platform builds.
#
# The context validation takes one for its tests rather than for the library. Its own side when false
# is four asserts, and four test cases hold invalid-context trap checks that are undefined without it,
# so this is the build that shows they are guarded.
#
# The eviction count takes one for the other side of that: it is a macro and not a setting, and it is
# off in every ordinary build, so its checks in the spill tests compile only here, and this is the
# build that runs them.
#
# The spill period of the boost takes no variant. The settings test, test_joblet_tree_settings.cpp,
# builds a tree with another period in the ordinary suite, which is what a setting being part of the
# type makes possible.
add_joblet_test_variant(no_release_cache JOBLET_TEST_FREE_ENTRY_RELEASE_CACHE=0)
add_joblet_test_variant(cache_by_index JOBLET_TEST_FREE_ENTRY_CACHE_BY_POINTER=0)
add_joblet_test_variant(cache_by_pointer JOBLET_TEST_FREE_ENTRY_CACHE_BY_POINTER=1)
add_joblet_test_variant(no_defer_clear JOBLET_TEST_DEFER_CACHED_LEAF_CLEAR=0)
add_joblet_test_variant(no_drain_split JOBLET_TEST_SPLIT_DRAIN=0)
add_joblet_test_variant(no_validate_context JOBLET_TEST_VALIDATE_CONTEXT=0)
add_joblet_test_variant(acquire_walk JOBLET_TEST_RELAXED_PRIORITY_WALK=0)
add_joblet_test_variant(relaxed_walk JOBLET_TEST_RELAXED_PRIORITY_WALK=1)
add_joblet_test_variant(eviction_stats JOBLET_EVICTION_STATS)
