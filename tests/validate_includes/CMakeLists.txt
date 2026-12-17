project(joblet_validate_includes CXX)

# Generate one translation unit for each public header so that missing includes
# or header-order bugs fail the build immediately.

# Grab all public header files
file(GLOB ALL_PUBLIC_HEADER_FILES LIST_DIRECTORIES false
	${PROJECT_SOURCE_DIR}/../../includes/joblet/*.h)

# Generate the single-include source files
set(GENERATED_INCLUDE_SOURCES)
foreach(HEADER_FILE ${ALL_PUBLIC_HEADER_FILES})
	file(RELATIVE_PATH HEADER_INCLUDE_PATH "${PROJECT_SOURCE_DIR}/../../includes" "${HEADER_FILE}")

	set(JOBLET_SINGLE_INCLUDE_NAME "${HEADER_INCLUDE_PATH}")

	string(REPLACE "/" "_" HEADER_SANITIZED_FILENAME "${HEADER_INCLUDE_PATH}")
	string(REPLACE "\\" "_" HEADER_SANITIZED_FILENAME "${HEADER_SANITIZED_FILENAME}")

	set(GENERATED_FILE "${PROJECT_BINARY_DIR}/single_include_${HEADER_SANITIZED_FILENAME}.cpp")
	configure_file("${PROJECT_SOURCE_DIR}/single_include.cpp.in" "${GENERATED_FILE}" @ONLY)
	list(APPEND GENERATED_INCLUDE_SOURCES "${GENERATED_FILE}")
endforeach()

create_source_groups("${GENERATED_INCLUDE_SOURCES}" ${PROJECT_BINARY_DIR})

add_library(${PROJECT_NAME} STATIC ${GENERATED_INCLUDE_SOURCES})

setup_default_compiler_flags(${PROJECT_NAME})

target_link_libraries(${PROJECT_NAME} PRIVATE joblet)
