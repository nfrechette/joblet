project(joblet_bench CXX OBJCXX)

# Reject -counters on iOS because kperf requires root, which an iOS app never has. A hard error
# prevents a partial binary that bench/regen.py cannot distinguish from a counter build.
if(BUILD_COUNTER_BENCH)
	message(FATAL_ERROR "-counters does not build for iOS")
endif()

# Force these Google Benchmark options before add_subdirectory for the same reasons as
# bench/main_generic/CMakeLists.txt.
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

add_executable(${PROJECT_NAME} MACOSX_BUNDLE ${ALL_BENCH_SOURCE_FILES} "${PROJECT_SOURCE_DIR}/main.mm")

setup_default_compiler_flags(${PROJECT_NAME})

# The caller supplies the bundle identifier and Apple development team through make.py so Xcode can
# sign the app for a physical device.
set(JOBLET_IOS_BUNDLE_ID "com.joblet.bench" CACHE STRING "Bundle identifier of the iOS benchmark app")
set(JOBLET_IOS_TEAM "" CACHE STRING "Apple development team that signs the iOS benchmark app")

set_target_properties(${PROJECT_NAME} PROPERTIES
	MACOSX_BUNDLE_INFO_PLIST "${PROJECT_SOURCE_DIR}/Info.plist.in"
	MACOSX_BUNDLE_GUI_IDENTIFIER "${JOBLET_IOS_BUNDLE_ID}"
	MACOSX_BUNDLE_BUNDLE_NAME "joblet_bench"
	XCODE_ATTRIBUTE_PRODUCT_BUNDLE_IDENTIFIER "${JOBLET_IOS_BUNDLE_ID}"
	XCODE_ATTRIBUTE_TARGETED_DEVICE_FAMILY "1,2"
	XCODE_ATTRIBUTE_CLANG_ENABLE_OBJC_ARC YES)

if(JOBLET_IOS_TEAM)
	set_target_properties(${PROJECT_NAME} PROPERTIES
		XCODE_ATTRIBUTE_CODE_SIGN_IDENTITY "Apple Development"
		XCODE_ATTRIBUTE_CODE_SIGN_STYLE Automatic
		XCODE_ATTRIBUTE_DEVELOPMENT_TEAM "${JOBLET_IOS_TEAM}")
endif()

# Work Contracts comparison arm, compiled directly as in bench/main_generic/CMakeLists.txt.
# This build omits the console driver wc_ref, so its host row has no iOS counterpart.
if(BUILD_WC_BENCH)
	set(WORK_CONTRACT_DIR "${PROJECT_SOURCE_DIR}/../../external/work_contract")
	set(BUILDINGCPP_INCLUDE_DIR "${PROJECT_SOURCE_DIR}/../../external/buildingcpp_include")

	if(NOT EXISTS "${WORK_CONTRACT_DIR}/src/library/work_contract/work_contract_group.h")
		message(FATAL_ERROR "-compare_wc needs the submodules: git submodule update --init external/work_contract external/buildingcpp_include")
	endif()

	target_include_directories(${PROJECT_NAME} SYSTEM PRIVATE "${WORK_CONTRACT_DIR}/src" "${BUILDINGCPP_INCLUDE_DIR}/src")
	target_sources(${PROJECT_NAME} PRIVATE "${WORK_CONTRACT_DIR}/src/library/work_contract/work_contract_this.cpp")
	target_compile_definitions(${PROJECT_NAME} PRIVATE JOBLET_BENCH_COMPARE_WC)
	set_source_files_properties("${WORK_CONTRACT_DIR}/src/library/work_contract/work_contract_this.cpp"
		PROPERTIES COMPILE_OPTIONS "-w")
endif()

# oneTBB comparison arm, configured as in bench/main_generic/CMakeLists.txt. Keep it as a shared
# library because a static build disables IPO. On iOS, Xcode embeds and signs it as a framework.
if(BUILD_TBB_BENCH)
	set(ONETBB_DIR "${PROJECT_SOURCE_DIR}/../../external/onetbb")

	if(NOT EXISTS "${ONETBB_DIR}/include/oneapi/tbb.h")
		message(FATAL_ERROR "-compare_tbb needs the submodule: git submodule update --init external/onetbb")
	endif()

	set(TBB_TEST OFF CACHE BOOL "No need to run oneTBB's tests" FORCE)
	set(TBB_EXAMPLES OFF CACHE BOOL "We only consume oneTBB, we do not ship its examples" FORCE)
	set(TBB_STRICT OFF CACHE BOOL "oneTBB is not ours to make warning clean" FORCE)
	set(TBB_INSTALL OFF CACHE BOOL "We only consume oneTBB, we do not ship it" FORCE)
	set(TBBMALLOC_BUILD OFF CACHE BOOL "Nothing here uses their allocator" FORCE)
	set(TBB_BUILD_APPLE_FRAMEWORKS ON CACHE BOOL "iOS embeds a shared library as a framework" FORCE)
	add_subdirectory("${ONETBB_DIR}" onetbb EXCLUDE_FROM_ALL)

	target_include_directories(${PROJECT_NAME} SYSTEM PRIVATE "${ONETBB_DIR}/include")
	target_link_libraries(${PROJECT_NAME} PRIVATE TBB::tbb)
	target_compile_definitions(${PROJECT_NAME} PRIVATE JOBLET_BENCH_COMPARE_TBB)

	set_target_properties(${PROJECT_NAME} PROPERTIES
		XCODE_EMBED_FRAMEWORKS TBB::tbb
		XCODE_EMBED_FRAMEWORKS_CODE_SIGN_ON_COPY ON
		XCODE_ATTRIBUTE_LD_RUNPATH_SEARCH_PATHS "@executable_path/Frameworks")
endif()

target_link_libraries(${PROJECT_NAME} PRIVATE joblet benchmark "-framework UIKit" "-framework Foundation")
