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

// This translation unit builds the fast ISA 4-priority tree for the default and multi-domain
// topologies.
//
// In optimized builds, joblet/CMakeLists.txt compiles this file with -march=armv8.2-a+rcpc on
// Android arm64 for inline LSE atomics and ldapr loads. On x86-64, it uses -march=x86-64-v3 (or
// /arch:AVX2 on MSVC) for POPCNT, BMI1, and BMI2.
//
// Debug builds omit the fast ISA flags so uninlined standard-library helpers cannot leak fast
// instructions into weak symbols. cmake/check_dispatch_symbols.cmake verifies that this object
// defines no weak or COMDAT code symbols.

#include "joblet/joblet_tree.h"

#include "dispatch_internal.h"

namespace
{
	// Keep the settings struct in an anonymous namespace so every fast_tree_t function gets
	// internal linkage and exports no weak symbol.
	//
	// This build runs only on x86-64 or AArch64 cores with RCpc, so it uses the acquire priority
	// walk (ldapr on ARMv8.2+RCpc).
	struct fast_dispatch_settings_t : joblet::joblet_tree_settings_t
	{
		static constexpr bool k_relaxed_priority_walk = false;
	};

	using fast_tree_t = joblet::joblet_tree_t<joblet::k_dispatch_num_priorities, fast_dispatch_settings_t>;

	// Derive from fast_dispatch_settings_t to keep the same walk policy and internal linkage
	// for the multi-domain topology.
	struct fast_multi_domain_dispatch_settings_t : fast_dispatch_settings_t
	{
		static constexpr joblet::joblet_tree_topology_t k_topology = joblet::joblet_tree_topology_t::multi_domain;
	};

	using fast_multi_domain_tree_t = joblet::joblet_tree_t<joblet::k_dispatch_num_priorities, fast_multi_domain_dispatch_settings_t>;
}

namespace joblet
{
	namespace joblet_impl
	{
		// Use constinit so dispatch_select.cpp can read these tables during load-time initialization.
		constinit const joblet_dispatch_table_t k_fast_dispatch_table =
			make_dispatch_table<fast_tree_t>("fast", k_joblet_compiled_cpu_features);

		constinit const joblet_dispatch_table_t k_fast_multi_domain_dispatch_table =
			make_dispatch_table<fast_multi_domain_tree_t>("fast", k_joblet_compiled_cpu_features);
	}
}
