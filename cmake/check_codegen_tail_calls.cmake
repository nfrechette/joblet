# Copyright Nicholas Frechette

# Verifies that the hot leaf functions in joblet_codegen stay frameless and end in tail jumps.
#
# Several cold helpers in joblet_tree_t carry JOBLET_FORCE_NOINLINE so that add, try_remove
# (default and masked), drain_local, try_remove_masked_held and try_remove_spilled_joblet_on_miss,
# the spill gate that every miss reaches, keep no stack frame and reach their slow paths through
# tail jumps. Compilers do not enforce that contract on their own, so
# this script disassembles the joblet_codegen object file and checks the machine instructions.
#
# Unoptimized builds, sanitizer builds, and pure MSVC (cl.exe) skip this check because they add
# instrumentation calls or do not guarantee frameless tail jumps. Windows enforces the contract
# through clang-cl with llvm-objdump.
#
# Arguments, passed as -D definitions before -P:
#   TOOL_TYPE     OTOOL or OBJDUMP
#   TOOL          path to otool, llvm-objdump, or objdump
#   CXXFILT       path to c++filt (required when TOOL_TYPE is OTOOL)
#   CONFIG        build configuration ($<CONFIG>)
#   COMPILER_ID   CMAKE_CXX_COMPILER_ID
#   SANITIZER     JOBLET_SANITIZER (none, tsan, asan, or ubsan)
#   ARCH          target architecture hint (arm64 or x86_64, optional)
#   OBJECTS       joblet_codegen object files, separated by ';'

cmake_minimum_required(VERSION 3.12)

string(TOUPPER "${CONFIG}" CONFIG_UPPER)
if(NOT CONFIG_UPPER STREQUAL "RELEASE"
	AND NOT CONFIG_UPPER STREQUAL "RELWITHDEBINFO"
	AND NOT CONFIG_UPPER STREQUAL "MINSIZEREL")
	message(STATUS "Skipping codegen tail-call check for unoptimized config '${CONFIG}'")
	return()
endif()

if(DEFINED SANITIZER AND NOT SANITIZER STREQUAL "" AND NOT SANITIZER STREQUAL "none")
	message(STATUS "Skipping codegen tail-call check for sanitizer '${SANITIZER}'")
	return()
endif()

if(DEFINED COMPILER_ID AND COMPILER_ID STREQUAL "MSVC")
	message(STATUS "Skipping codegen tail-call check for MSVC (enforced on clang-cl)")
	return()
endif()

if(NOT OBJECTS)
	message(FATAL_ERROR "OBJECTS is empty in check_codegen_tail_calls.cmake")
endif()

# Normalize target architecture from ARCH hint, or detect from disassembly output later.
set(_arch "")
if(DEFINED ARCH)
	string(TOLOWER "${ARCH}" _arch_lower)
	if(_arch_lower MATCHES "^(arm64|aarch64)$")
		set(_arch "arm64")
	elseif(_arch_lower MATCHES "^(x86_64|x64|amd64)$")
		set(_arch "x86_64")
	endif()
endif()

# Map a demangled function symbol to one of the five checked contract slots, or empty if unchecked.
function(_classify_symbol _sym _out_slot)
	set(${_out_slot} "" PARENT_SCOPE)

	if(_sym MATCHES "\\.cold\\." OR NOT _sym MATCHES "joblet_tree_t<")
		return()
	endif()

	if(_sym MATCHES "::add\\(")
		# Single-joblet add takes joblet_t& (never a pointer array like batch add).
		if(_sym MATCHES "joblet_t" AND _sym MATCHES "&" AND NOT _sym MATCHES "\\*")
			set(${_out_slot} "add" PARENT_SCOPE)
		endif()
	elseif(_sym MATCHES "::try_remove\\(")
		# Masked try_remove takes (context&, unsigned int, unsigned long long / unsigned __int64).
		# Default try_remove takes only (context&).
		if(_sym MATCHES "::try_remove\\([^)]*(unsigned int|uint32_t)")
			set(${_out_slot} "try_remove_masked" PARENT_SCOPE)
		else()
			set(${_out_slot} "try_remove" PARENT_SCOPE)
		endif()
	elseif(_sym MATCHES "::drain_local\\(")
		set(${_out_slot} "drain_local" PARENT_SCOPE)
	elseif(_sym MATCHES "::try_remove_masked_held\\(")
		set(${_out_slot} "try_remove_masked_held" PARENT_SCOPE)
	elseif(_sym MATCHES "::try_remove_spilled_joblet_on_miss\\(")
		set(${_out_slot} "try_remove_spilled_joblet_on_miss" PARENT_SCOPE)
	endif()
endfunction()

# Validate one collected function body against the frameless and tail-jump contract.
function(_verify_function _slot _sym _arch_mode _is_win64 _insns_var _reloc_addrs_var _failures_var)
	set(_insns "${${_insns_var}}")
	set(_reloc_addrs "${${_reloc_addrs_var}}")
	set(_local_failures "")

	set(_tail_jump_count 0)
	set(_outline_atomic_count 0)
	set(_callee_saved_push_count 0)
	set(_last_mnemonic "")
	set(_first_addr "")
	set(_last_addr "")

	foreach(_entry ${_insns})
		string(REPLACE "|" ";" _parts "${_entry}")
		list(GET _parts 0 _addr)
		list(GET _parts 1 _mnemonic)
		list(GET _parts 2 _operands)
		list(GET _parts 3 _has_reloc)
		list(GET _parts 4 _is_outline_atomic)

		if(_first_addr STREQUAL "")
			set(_first_addr "${_addr}")
		endif()
		set(_last_addr "${_addr}")
		if(_is_outline_atomic STREQUAL "1")
			math(EXPR _outline_atomic_count "${_outline_atomic_count} + 1")
		endif()
	endforeach()

	math(EXPR _start_val "0x${_first_addr}")
	math(EXPR _end_val "0x${_last_addr}")

	foreach(_entry ${_insns})
		string(REPLACE "|" ";" _parts "${_entry}")
		list(GET _parts 0 _addr)
		list(GET _parts 1 _mnemonic)
		list(GET _parts 2 _operands)
		list(GET _parts 3 _has_reloc)
		list(GET _parts 4 _is_outline_atomic)

		string(TOLOWER "${_mnemonic}" _mn)

		# Track the last non-padding instruction so we verify the function ends cleanly.
		if(NOT _mn MATCHES "^(nop|nopw|nopl|int3|ud2|data16|cs|xchg)$")
			set(_last_mnemonic "${_mn}")
		endif()

		if(_arch_mode STREQUAL "arm64")
			if(_mn MATCHES "^(bl|blr|blraa|blrab|blraaz|blrabz)$")
				# Generic armv8-a Linux builds enable -moutline-atomics by default and lower atomic
				# read-modify-writes to __aarch64_* helper calls. Allow those runtime helpers, and
				# still reject every non-tail call to tree code or traps.
				if(NOT _is_outline_atomic STREQUAL "1")
					list(APPEND _local_failures "non-tail call at 0x${_addr}: ${_mnemonic} ${_operands}")
				endif()
			endif()

			if(_outline_atomic_count EQUAL 0 AND _operands MATCHES "(^|[^a-zA-Z0-9_])sp([^a-zA-Z0-9_]|$)")
				list(APPEND _local_failures "stack access at 0x${_addr}: ${_mnemonic} ${_operands}")
			endif()

			if(_mn STREQUAL "b" OR _mn STREQUAL "br")
				set(_is_external FALSE)
				if(_has_reloc STREQUAL "1")
					set(_is_external TRUE)
				else()
					list(FIND _reloc_addrs "${_addr}" _reloc_idx)
					if(NOT _reloc_idx EQUAL -1)
						set(_is_external TRUE)
					elseif(_operands MATCHES "<(.+)>$")
						string(REGEX REPLACE "\\+0x[0-9a-fA-F]+$" "" _target_sym "${CMAKE_MATCH_1}")
						if(NOT _target_sym STREQUAL _sym)
							set(_is_external TRUE)
						endif()
					elseif(_operands MATCHES "^0x([0-9a-fA-F]+)")
						math(EXPR _target_val "0x${CMAKE_MATCH_1}")
						if(_target_val LESS _start_val OR _target_val GREATER _end_val)
							set(_is_external TRUE)
						endif()
					endif()
				endif()

				if(_is_external)
					math(EXPR _tail_jump_count "${_tail_jump_count} + 1")
				endif()
			endif()
		else()
			# x86-64 (System V or Win64)
			if(_mn MATCHES "^call")
				list(APPEND _local_failures "non-tail call at 0x${_addr}: ${_mnemonic} ${_operands}")
			endif()

			# No stack frame allocation on any checked function. On Win64, older clang-cl versions
			# use one 8-byte spill slot (pushq %rax / addq $0x8, %rsp) in drain_local with no call
			# frame (a Win64 call frame needs at least 0x20 bytes of shadow space).
			if(_mn MATCHES "^(sub|add)" AND _operands MATCHES "(^|[^a-zA-Z0-9_])%?rsp([^a-zA-Z0-9_]|$)")
				if(NOT (_is_win64 AND _slot STREQUAL "drain_local" AND _operands MATCHES "^\\$(0x)?8,[ \t]*%?rsp$"))
					list(APPEND _local_failures "stack frame adjustment at 0x${_addr}: ${_mnemonic} ${_operands}")
				endif()
			endif()

			# Callee-saved register pushes are allowed in drain_local on x86-64 (Win64 and System V
			# save callee-saved registers across the reservation loop without a call frame). On
			# Win64, try_remove keeps at most one callee-saved push because Win64 has only seven
			# volatile integer registers. Frame-pointer chain push %rbp is tolerated because modern
			# Linux distros and macOS x86-64 default to -fno-omit-frame-pointer.
			if(NOT _slot STREQUAL "drain_local" AND _mn MATCHES "^push")
				if(NOT _operands MATCHES "^[ \t]*%?rbp[ \t]*$")
					math(EXPR _callee_saved_push_count "${_callee_saved_push_count} + 1")
					if(NOT (_is_win64 AND _slot STREQUAL "try_remove" AND _callee_saved_push_count EQUAL 1))
						list(APPEND _local_failures "register spill push at 0x${_addr}: ${_mnemonic} ${_operands}")
					endif()
				endif()
			endif()

			# Match both unconditional (jmp/jmpq) and conditional (je/jne/...) tail jumps to an
			# external target, because x86-64-v3 lowers some tail calls to conditional tail jumps.
			if(_mn MATCHES "^j[a-z]+$")
				set(_is_external FALSE)
				if(_has_reloc STREQUAL "1")
					set(_is_external TRUE)
				else()
					list(FIND _reloc_addrs "${_addr}" _reloc_idx)
					if(NOT _reloc_idx EQUAL -1)
						set(_is_external TRUE)
					elseif(_operands MATCHES "<(.+)>$")
						string(REGEX REPLACE "\\+0x[0-9a-fA-F]+$" "" _target_sym "${CMAKE_MATCH_1}")
						if(NOT _target_sym STREQUAL _sym)
							set(_is_external TRUE)
						endif()
					elseif(_operands MATCHES "^(0x)?([0-9a-fA-F]+)")
						math(EXPR _target_val "0x${CMAKE_MATCH_2}")
						if(_target_val LESS _start_val OR _target_val GREATER _end_val)
							set(_is_external TRUE)
						endif()
					endif()
				endif()

				if(_is_external)
					math(EXPR _tail_jump_count "${_tail_jump_count} + 1")
				endif()
			endif()
		endif()
	endforeach()

	if(_tail_jump_count EQUAL 0)
		list(APPEND _local_failures "no external tail jump found")
	endif()

	if(_arch_mode STREQUAL "arm64")
		if(NOT _last_mnemonic MATCHES "^(ret|retaa|retab|b|br)$")
			list(APPEND _local_failures "ends with '${_last_mnemonic}' instead of ret or tail jump")
		endif()
	else()
		if(NOT _last_mnemonic MATCHES "^(ret|retq|jmp|jmpq)$")
			list(APPEND _local_failures "ends with '${_last_mnemonic}' instead of ret or tail jump")
		endif()
	endif()

	if(_local_failures)
		list(JOIN _local_failures "\n    " _joined)
		set(_prev "${${_failures_var}}")
		list(APPEND _prev "${_slot} (${_sym}):\n    ${_joined}")
		set(${_failures_var} "${_prev}" PARENT_SCOPE)
	elseif(_outline_atomic_count GREATER 0)
		message(STATUS "OK ${_slot}: ${_outline_atomic_count} outline-atomic call(s), 0 other calls, ${_tail_jump_count} tail jump(s)")
	else()
		message(STATUS "OK ${_slot}: frameless, 0 calls, ${_tail_jump_count} tail jump(s)")
	endif()
endfunction()

set(_required_slots "add;try_remove;try_remove_masked;drain_local;try_remove_masked_held;try_remove_spilled_joblet_on_miss")
set(_single_subtree_required_slots "add;try_remove;try_remove_masked;drain_local;try_remove_spilled_joblet_on_miss")
set(_failures "")

foreach(_object ${OBJECTS})
	if(NOT EXISTS "${_object}")
		message(FATAL_ERROR "Object file '${_object}' does not exist")
	endif()

	set(_seen_slots "")

	set(_reloc_addrs "")
	set(_disasm "")

	if(TOOL_TYPE STREQUAL "OTOOL")
		if(NOT CXXFILT)
			message(FATAL_ERROR "CXXFILT is required when TOOL_TYPE is OTOOL")
		endif()

		execute_process(
			COMMAND "${TOOL}" -tvV "${_object}"
			COMMAND "${CXXFILT}"
			OUTPUT_VARIABLE _disasm
			RESULT_VARIABLE _tool_result
		)
		if(NOT _tool_result EQUAL 0)
			message(FATAL_ERROR "'${TOOL} -tvV' failed on '${_object}'")
		endif()

		execute_process(
			COMMAND "${TOOL}" -rv "${_object}"
			OUTPUT_VARIABLE _reloc_out
			RESULT_VARIABLE _reloc_result
		)
		if(NOT _reloc_result EQUAL 0)
			message(FATAL_ERROR "'${TOOL} -rv' failed on '${_object}'")
		endif()

		string(REPLACE "\r\n" "\n" _reloc_out "${_reloc_out}")
		string(REPLACE ";" "__SEMI__" _reloc_out "${_reloc_out}")
		string(REPLACE "\n" ";" _reloc_lines "${_reloc_out}")
		set(_in_text_relocs FALSE)
		foreach(_rline IN LISTS _reloc_lines)
			if(_rline MATCHES "^Relocation information \\(([^)]+)\\)")
				if(CMAKE_MATCH_1 STREQUAL "__TEXT,__text")
					set(_in_text_relocs TRUE)
				else()
					set(_in_text_relocs FALSE)
				endif()
			elseif(_in_text_relocs AND _rline MATCHES "^([0-9a-fA-F]+)[ \t]+True[ \t]+.*[ \t]+(BR26|BRANCH)[ \t]+")
				string(REGEX REPLACE "^0+([0-9a-fA-F]+)$" "\\1" _raddr "${CMAKE_MATCH_1}")
				string(TOLOWER "${_raddr}" _raddr)
				list(APPEND _reloc_addrs "${_raddr}")
			endif()
		endforeach()

	elseif(TOOL_TYPE STREQUAL "OBJDUMP")
		execute_process(
			COMMAND "${TOOL}" -d -r --demangle --no-show-raw-insn "${_object}"
			OUTPUT_VARIABLE _disasm
			RESULT_VARIABLE _tool_result
		)
		if(NOT _tool_result EQUAL 0)
			message(FATAL_ERROR "'${TOOL} -d -r --demangle --no-show-raw-insn' failed on '${_object}'")
		endif()

	else()
		message(FATAL_ERROR "Unknown TOOL_TYPE '${TOOL_TYPE}' in check_codegen_tail_calls.cmake")
	endif()

	if(_arch STREQUAL "")
		if(_disasm MATCHES "arm64|aarch64|ldapr|ldaddl|ldclra")
			set(_arch "arm64")
		else()
			set(_arch "x86_64")
		endif()
	endif()

	set(_is_win64 FALSE)
	if(_arch STREQUAL "x86_64" AND (WIN32 OR _disasm MATCHES "IMAGE_REL_AMD64_"))
		set(_is_win64 TRUE)
	endif()

	string(REPLACE "\r\n" "\n" _disasm "${_disasm}")
	string(REPLACE ";" "__SEMI__" _disasm "${_disasm}")
	string(REPLACE "|" "__PIPE__" _disasm "${_disasm}")
	string(REPLACE "\n" ";" _lines "${_disasm}")

	set(_cur_sym "")
	set(_cur_slot "")
	set(_cur_insns "")

	foreach(_line IN LISTS _lines)
		set(_new_sym "")
		if(TOOL_TYPE STREQUAL "OTOOL")
			if(NOT _line MATCHES "\\.o:$" AND NOT _line MATCHES "section$")
				if(_line MATCHES "^([^ \t0-9].*):$")
					set(_new_sym "${CMAKE_MATCH_1}")
				endif()
			endif()
		else()
			if(_line MATCHES "^[0-9a-fA-F]+ <(.+)>:$")
				set(_new_sym "${CMAKE_MATCH_1}")
			endif()
		endif()

		if(NOT _new_sym STREQUAL "")
			if(NOT _cur_slot STREQUAL "")
				_verify_function("${_cur_slot}" "${_cur_sym}" "${_arch}" "${_is_win64}" _cur_insns _reloc_addrs _failures)
				list(APPEND _seen_slots "${_cur_slot}")
			endif()
			set(_cur_sym "${_new_sym}")
			_classify_symbol("${_cur_sym}" _cur_slot)
			set(_cur_insns "")
			continue()
		endif()

		if(_cur_slot STREQUAL "")
			continue()
		endif()

		# Relocation line emitted after an instruction in objdump -r output.
		if(TOOL_TYPE STREQUAL "OBJDUMP" AND _line MATCHES "(RELOC|R_X86_64_|R_AARCH64_|IMAGE_REL_)")
			list(LENGTH _cur_insns _num_insns)
			if(_num_insns GREATER 0)
				math(EXPR _last_idx "${_num_insns} - 1")
				list(GET _cur_insns ${_last_idx} _prev_entry)
				set(_reloc_outline_atomic "0")
				if(_line MATCHES "R_AARCH64_CALL26[ \t]+__aarch64_(ld|st|swp|cas)")
					set(_reloc_outline_atomic "1")
				endif()
				string(REGEX REPLACE "\\|[01]\\|[01]$" "|1|${_reloc_outline_atomic}" _prev_entry "${_prev_entry}")
				list(REMOVE_AT _cur_insns ${_last_idx})
				list(APPEND _cur_insns "${_prev_entry}")
			endif()
			continue()
		endif()

		if(TOOL_TYPE STREQUAL "OTOOL")
			if(_line MATCHES "^([0-9a-fA-F]+)\t([a-zA-Z][a-zA-Z0-9.]*)(.*)$")
				set(_raw_addr "${CMAKE_MATCH_1}")
				set(_mn "${CMAKE_MATCH_2}")
				set(_raw_ops "${CMAKE_MATCH_3}")
				string(REGEX REPLACE "^0+([0-9a-fA-F]+)$" "\\1" _addr "${_raw_addr}")
				string(TOLOWER "${_addr}" _addr)
				string(STRIP "${_raw_ops}" _ops)
				list(APPEND _cur_insns "${_addr}|${_mn}|${_ops}|0|0")
			endif()
		else()
			if(_line MATCHES "^[ \t]*([0-9a-fA-F]+):[ \t]+([a-zA-Z][a-zA-Z0-9.]*)(.*)$")
				set(_raw_addr "${CMAKE_MATCH_1}")
				set(_mn "${CMAKE_MATCH_2}")
				set(_raw_ops "${CMAKE_MATCH_3}")
				string(REGEX REPLACE "^0+([0-9a-fA-F]+)$" "\\1" _addr "${_raw_addr}")
				string(TOLOWER "${_addr}" _addr)
				string(STRIP "${_raw_ops}" _ops)
				# Strip trailing disassembly comments starting with __SEMI__ or #.
				string(REGEX REPLACE "__SEMI__.*$" "" _ops "${_ops}")
				string(STRIP "${_ops}" _ops)
				list(APPEND _cur_insns "${_addr}|${_mn}|${_ops}|0|0")
			endif()
		endif()
	endforeach()

	if(NOT _cur_slot STREQUAL "")
		_verify_function("${_cur_slot}" "${_cur_sym}" "${_arch}" "${_is_win64}" _cur_insns _reloc_addrs _failures)
		list(APPEND _seen_slots "${_cur_slot}")
	endif()

	get_filename_component(_object_name "${_object}" NAME)
	if(_object_name MATCHES "single_subtree")
		set(_obj_required_slots "${_single_subtree_required_slots}")
	else()
		set(_obj_required_slots "${_required_slots}")
	endif()

	foreach(_req ${_obj_required_slots})
		list(FIND _seen_slots "${_req}" _idx)
		if(_idx EQUAL -1)
			list(APPEND _failures "missing expected symbol for '${_req}' in ${_object_name}")
		endif()
	endforeach()
endforeach()

if(_failures)
	list(JOIN _failures "\n  " _failures_text)
	message(FATAL_ERROR
		"Codegen tail-call check failed on joblet_codegen (${_arch}):\n  ${_failures_text}\n"
		"See [Tail Calls] in includes/joblet/impl/joblet_tree.layout.impl.h.")
endif()
