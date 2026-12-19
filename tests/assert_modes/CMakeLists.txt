project(joblet_assert_modes CXX)

function(add_joblet_assert_mode_test _target_name _source_file)
	add_executable(${_target_name} "${PROJECT_SOURCE_DIR}/${_source_file}")
	target_link_libraries(${_target_name} PRIVATE joblet)
	target_compile_definitions(${_target_name} PRIVATE ${ARGN})
	setup_default_compiler_flags(${_target_name})

	if(MSVC)
		if(CPU_INSTRUCTION_SET MATCHES "arm64" OR CMAKE_CXX_COMPILER_ID MATCHES "Clang")
			target_compile_options(${_target_name} PRIVATE /EHsc)
		endif()
	endif()

	if(NOT IS_CROSS_COMPILING)
		add_test(NAME ${_target_name} COMMAND ${_target_name})
	endif()
endfunction()

add_joblet_assert_mode_test(joblet_assert_disabled_test test_assert_disabled.cpp)
add_joblet_assert_mode_test(joblet_assert_abort_test test_assert_abort.cpp JOBLET_ON_ASSERT_ABORT)
add_joblet_assert_mode_test(joblet_assert_throw_test test_assert_throw.cpp JOBLET_ON_ASSERT_THROW)
add_joblet_assert_mode_test(joblet_assert_custom_fn_test test_assert_custom_fn.cpp)
add_joblet_assert_mode_test(joblet_assert_custom_macro_test test_assert_custom_macro.cpp)
