////////////////////////////////////////////////////////////////////////////////
// The MIT License (MIT)
//
// Copyright (c) 2026 Nicholas Frechette & Joblet contributors
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.
////////////////////////////////////////////////////////////////////////////////

// This translation unit builds the portable ISA 4-priority tree for the default and multi-domain
// topologies.
//
// On Android arm64, joblet/CMakeLists.txt compiles this file with -march=armv8-a
// -mno-outline-atomics. Those flags keep ARMv8.0 compatibility and inline LL/SC atomics instead of
// outline helper calls.
// On x86-64, joblet/CMakeLists.txt compiles this file at baseline x86-64 (SSE2, no POPCNT or AVX2).

#include "joblet/joblet_tree.h"

#include "dispatch_internal.h"

namespace
{
	// Keep the settings struct in an anonymous namespace so every portable_tree_t function gets
	// internal linkage and cannot collide with fast_tree_t or caller trees.
	//
	// Set k_relaxed_priority_walk explicitly instead of the macro default. On AArch64, this build
	// targets cores without RCpc, so the relaxed walk avoids ldar cost. On x86-64, both settings
	// emit the same instructions.
	struct portable_dispatch_settings_t : joblet::joblet_tree_settings_t
	{
#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
		static constexpr bool k_relaxed_priority_walk = true;
#else
		static constexpr bool k_relaxed_priority_walk = false;
#endif
	};

	using portable_tree_t = joblet::joblet_tree_t<joblet::k_dispatch_num_priorities, portable_dispatch_settings_t>;

	// Derive from portable_dispatch_settings_t to keep the same walk policy and internal linkage
	// for the multi-domain topology.
	struct portable_multi_domain_dispatch_settings_t : portable_dispatch_settings_t
	{
		static constexpr joblet::joblet_tree_topology_t k_topology = joblet::joblet_tree_topology_t::multi_domain;
	};

	using portable_multi_domain_tree_t = joblet::joblet_tree_t<joblet::k_dispatch_num_priorities, portable_multi_domain_dispatch_settings_t>;
}

namespace joblet
{
	namespace joblet_impl
	{
		// Use constinit so dispatch_select.cpp can read these tables during load-time initialization.
		constinit const joblet_dispatch_table_t k_portable_dispatch_table =
			make_dispatch_table<portable_tree_t>("portable", k_joblet_compiled_cpu_features);

		constinit const joblet_dispatch_table_t k_portable_multi_domain_dispatch_table =
			make_dispatch_table<portable_multi_domain_tree_t>("portable", k_joblet_compiled_cpu_features);
	}
}
