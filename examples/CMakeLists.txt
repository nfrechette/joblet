cmake_minimum_required(VERSION 3.21...3.25)
project(joblet_examples_root NONE)

# There is no platform dispatcher here, unlike tests/ and bench/. Those dispatch to a main_generic/
# because they keep a place for an Android, iOS or Emscripten entry point. An example is a console
# program that prints and returns, so a dispatcher tier would only add empty directories.

# Adds one example. Each example is one folder that holds a single main.cpp, so that a reader can
# open the file and see the whole program without following an include.
function(add_joblet_example _example_directory _example_target)
	set(EXAMPLE_SOURCE_FILES "${PROJECT_SOURCE_DIR}/${_example_directory}/main.cpp")

	foreach(_extra_file ${ARGN})
		list(APPEND EXAMPLE_SOURCE_FILES "${PROJECT_SOURCE_DIR}/${_example_directory}/${_extra_file}")
	endforeach()

	create_source_groups("${EXAMPLE_SOURCE_FILES}" ${PROJECT_SOURCE_DIR})

	add_executable(${_example_target} ${EXAMPLE_SOURCE_FILES})

	setup_default_compiler_flags(${_example_target})

	if(MSVC)
		if(CPU_INSTRUCTION_SET MATCHES "arm64" OR CMAKE_CXX_COMPILER_ID MATCHES "Clang")
			# Exceptions are not enabled by default for ARM targets and clang-cl, enable them
			target_compile_options(${_example_target} PRIVATE /EHsc)
		endif()
	endif()

	target_link_libraries(${_example_target} PRIVATE joblet::joblet)

	if(NOT IS_CROSS_COMPILING)
		# Run each example as a test. Building an example only shows that it still compiles against
		# the API. Running it is what shows that it still works, which is why every example is
		# deterministic, is quick, and returns non-zero when it does not get the result it expects.
		add_test(NAME ${_example_target} COMMAND ${_example_target})
	endif()

	install(TARGETS ${_example_target} RUNTIME DESTINATION bin)
endfunction()

add_joblet_example(function_pointer_dispatch joblet_example_function_pointer)
add_joblet_example(vtable_dispatch joblet_example_vtable)
add_joblet_example(joblet_as_member joblet_example_member)
add_joblet_example(render_thread_and_workers joblet_example_render_thread)
add_joblet_example(event_count_workers joblet_example_event_count)
add_joblet_example(idle_wake_workers joblet_example_idle_wake)
add_joblet_example(boost_heartbeat joblet_example_boost_heartbeat)
add_joblet_example(tree_settings joblet_example_tree_settings)
add_joblet_example(steal_order joblet_example_steal_order)
add_joblet_example(tagged_dispatch joblet_example_tagged_dispatch)
add_joblet_example(tick_phases joblet_example_tick_phases)
add_joblet_example(tree_of_domains joblet_example_tree_of_domains)

if(TARGET joblet::dispatch)
	add_joblet_example(tree_dispatch joblet_example_tree_dispatch)
	target_link_libraries(joblet_example_tree_dispatch PRIVATE joblet::dispatch)
endif()

# Show the example documentation in the IDE
file(GLOB EXAMPLE_DOC_FILES LIST_DIRECTORIES false ${PROJECT_SOURCE_DIR}/*.md)
add_custom_target(${PROJECT_NAME} SOURCES ${EXAMPLE_DOC_FILES})
