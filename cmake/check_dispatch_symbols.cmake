# Copyright Nicholas Frechette

# Verifies that the fast ISA object(s) of joblet::dispatch define no weak or COMDAT code symbols.
#
# A weak or COMDAT symbol is a function or variable that more than one translation unit can define
# (for example, an inline function that the compiler did not inline). The linker keeps one copy and
# drops the others without error. If the fast ISA object defines one, the linker can select the
# fast copy for portable translation units, causing SIGILL on CPUs without the fast ISA features.
# A test run on a newer CPU cannot detect that fault, so this script checks the object directly.
#
# Unoptimized builds (Debug or empty CMAKE_BUILD_TYPE) compile dispatch_fast.cpp without fast ISA
# flags because inline standard-library helpers are not inlined at -O0, so those configs skip this
# check.
#
# Arguments, passed as -D definitions before -P:
#   TOOL_TYPE     NM_ELF, NM_MACHO, or DUMPBIN
#   TOOL          path to nm, llvm-nm, or dumpbin
#   CONFIG        build configuration ($<CONFIG>)
#   FAST_OBJECTS  fast ISA object files, separated by ';'

cmake_minimum_required(VERSION 3.12)

string(TOUPPER "${CONFIG}" CONFIG_UPPER)
if(NOT CONFIG_UPPER STREQUAL "RELEASE"
	AND NOT CONFIG_UPPER STREQUAL "RELWITHDEBINFO"
	AND NOT CONFIG_UPPER STREQUAL "MINSIZEREL")
	return()
endif()

set(LEAKED_SYMBOLS "")

foreach(_object ${FAST_OBJECTS})
	if(TOOL_TYPE STREQUAL "NM_ELF")
		execute_process(COMMAND "${TOOL}" --defined-only "${_object}"
			OUTPUT_VARIABLE _tool_output
			RESULT_VARIABLE _tool_result)

		if(NOT _tool_result EQUAL 0)
			message(FATAL_ERROR "'${TOOL}' failed on '${_object}'")
		endif()

		string(REPLACE "\r\n" "\n" _tool_output "${_tool_output}")
		string(REPLACE "\n" ";" _lines "${_tool_output}")

		foreach(_line ${_lines})
			if(_line MATCHES "^[0-9a-fA-F]* *[WV] (.+)$")
				list(APPEND LEAKED_SYMBOLS "${CMAKE_MATCH_1}")
			endif()
		endforeach()

	elseif(TOOL_TYPE STREQUAL "NM_MACHO")
		execute_process(COMMAND "${TOOL}" -m --defined-only "${_object}"
			OUTPUT_VARIABLE _tool_output
			RESULT_VARIABLE _tool_result)

		if(NOT _tool_result EQUAL 0)
			message(FATAL_ERROR "'${TOOL}' failed on '${_object}'")
		endif()

		string(REPLACE "\r\n" "\n" _tool_output "${_tool_output}")
		string(REPLACE "\n" ";" _lines "${_tool_output}")

		foreach(_line ${_lines})
			if(_line MATCHES "weak external.* ([^ ]+)$")
				list(APPEND LEAKED_SYMBOLS "${CMAKE_MATCH_1}")
			endif()
		endforeach()

	elseif(TOOL_TYPE STREQUAL "DUMPBIN")
		execute_process(COMMAND "${TOOL}" /HEADERS "${_object}"
			OUTPUT_VARIABLE _tool_output
			RESULT_VARIABLE _tool_result)

		if(NOT _tool_result EQUAL 0)
			message(FATAL_ERROR "'${TOOL}' failed on '${_object}'")
		endif()

		string(REPLACE "\r\n" "\n" _tool_output "${_tool_output}")
		string(REPLACE "\n" ";" _lines "${_tool_output}")

		set(_section_is_code FALSE)
		set(_section_comdat_sym "")

		foreach(_line ${_lines})
			if(_line MATCHES "^SECTION HEADER #")
				if(_section_is_code AND NOT _section_comdat_sym STREQUAL "")
					list(APPEND LEAKED_SYMBOLS "${_section_comdat_sym}")
				endif()
				set(_section_is_code FALSE)
				set(_section_comdat_sym "")
			elseif(_line MATCHES "^[ \t]+Code$")
				set(_section_is_code TRUE)
			elseif(_line MATCHES "COMDAT; sym= ([^ \t]+)")
				set(_section_comdat_sym "${CMAKE_MATCH_1}")
			endif()
		endforeach()

		if(_section_is_code AND NOT _section_comdat_sym STREQUAL "")
			list(APPEND LEAKED_SYMBOLS "${_section_comdat_sym}")
		endif()

	else()
		message(FATAL_ERROR "Unknown TOOL_TYPE '${TOOL_TYPE}' in check_dispatch_symbols.cmake")
	endif()
endforeach()

if(LEAKED_SYMBOLS)
	list(REMOVE_DUPLICATES LEAKED_SYMBOLS)
	list(JOIN LEAKED_SYMBOLS "\n  " LEAKED_SYMBOLS_TEXT)
	message(FATAL_ERROR
		"The fast ISA object of joblet::dispatch defines weak or COMDAT symbols.\n"
		"The linker can select the fast ISA copy for portable code and trigger SIGILL:\n"
		"  ${LEAKED_SYMBOLS_TEXT}\n"
		"See cmake/check_dispatch_symbols.cmake.")
endif()
