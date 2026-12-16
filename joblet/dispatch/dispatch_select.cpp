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

// This translation unit detects CPU features and selects the active joblet::dispatch table at load
// time. It omits joblet/joblet_tree.h so it compiles no tree code.

#include "dispatch_internal.h"

#if defined(__linux__) && defined(__aarch64__)
	#include <asm/hwcap.h>
	#include <sys/auxv.h>
#elif defined(__x86_64__) || defined(_M_X64)
	#if defined(_MSC_VER)
		#include <immintrin.h>
		#include <intrin.h>
	#elif defined(__GNUC__) || defined(__clang__)
		#include <cpuid.h>
	#endif
#endif

namespace joblet
{
	namespace
	{
#if defined(__x86_64__) || defined(_M_X64)
		void read_cpuid(uint32_t leaf, uint32_t subleaf, uint32_t out_regs[4]) noexcept
		{
#if defined(_MSC_VER)
			int regs[4] = {};
			__cpuidex(regs, static_cast<int>(leaf), static_cast<int>(subleaf));
			out_regs[0] = static_cast<uint32_t>(regs[0]);
			out_regs[1] = static_cast<uint32_t>(regs[1]);
			out_regs[2] = static_cast<uint32_t>(regs[2]);
			out_regs[3] = static_cast<uint32_t>(regs[3]);
#elif defined(__GNUC__) || defined(__clang__)
			__cpuid_count(leaf, subleaf, out_regs[0], out_regs[1], out_regs[2], out_regs[3]);
#else
			(void)leaf;
			(void)subleaf;
			out_regs[0] = 0;
			out_regs[1] = 0;
			out_regs[2] = 0;
			out_regs[3] = 0;
#endif
		}

		uint64_t read_xcr0() noexcept
		{
#if defined(__GNUC__) || defined(__clang__)
			uint32_t lo = 0;
			uint32_t hi = 0;
			__asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0U));
			return (static_cast<uint64_t>(hi) << 32) | static_cast<uint64_t>(lo);
#elif defined(_MSC_VER)
			return _xgetbv(0);
#else
			return 0;
#endif
		}

		bool detect_x86_64_v3() noexcept
		{
			uint32_t regs[4] = {};
			read_cpuid(0U, 0U, regs);
			const uint32_t max_leaf = regs[0];
			if (max_leaf < 7U)
				return false;

			// Leaf 1 ECX bits that x86-64-v2 and x86-64-v3 require:
			// SSE3 (0), SSSE3 (9), FMA (12), CMPXCHG16B (13), SSE4.1 (19), SSE4.2 (20),
			// MOVBE (22), POPCNT (23), OSXSAVE (27), AVX (28), F16C (29).
			constexpr uint32_t k_leaf1_ecx_mask =
				(1U << 0) | (1U << 9) | (1U << 12) | (1U << 13) |
				(1U << 19) | (1U << 20) | (1U << 22) | (1U << 23) |
				(1U << 27) | (1U << 28) | (1U << 29);

			read_cpuid(1U, 0U, regs);
			if ((regs[2] & k_leaf1_ecx_mask) != k_leaf1_ecx_mask)
				return false;

			// Verify that the OS saves and restores XMM (bit 1) and YMM (bit 2) register state.
			constexpr uint64_t k_xcr0_avx_mask = 0x6ULL;
			if ((read_xcr0() & k_xcr0_avx_mask) != k_xcr0_avx_mask)
				return false;

			// Leaf 7 subleaf 0 EBX bits that x86-64-v3 requires: BMI1 (3), AVX2 (5), BMI2 (8).
			constexpr uint32_t k_leaf7_ebx_mask = (1U << 3) | (1U << 5) | (1U << 8);
			read_cpuid(7U, 0U, regs);
			if ((regs[1] & k_leaf7_ebx_mask) != k_leaf7_ebx_mask)
				return false;

			// Extended leaf 0x80000001 ECX bits that x86-64-v2 and x86-64-v3 require:
			// LAHF/SAHF (0) and LZCNT (5).
			read_cpuid(0x80000000U, 0U, regs);
			const uint32_t max_ext_leaf = regs[0];
			if (max_ext_leaf < 0x80000001U)
				return false;

			constexpr uint32_t k_ext1_ecx_mask = (1U << 0) | (1U << 5);
			read_cpuid(0x80000001U, 0U, regs);
			if ((regs[2] & k_ext1_ecx_mask) != k_ext1_ecx_mask)
				return false;

			return true;
		}
#endif

		// Select the active table once at load time before main() starts.
		// The build tables use constinit, so they exist before this initializer runs.
		const joblet_dispatch_table_t* const g_selected_dispatch_table =
			&select_dispatch_table(detect_cpu_features());
	}

	joblet_cpu_features_t detect_cpu_features() noexcept
	{
		// Start with the features compiled into this file because the host CPU already runs it.
		joblet_cpu_features_t features = k_joblet_compiled_cpu_features;

#if defined(__linux__) && defined(__aarch64__)
		const unsigned long hwcap = getauxval(AT_HWCAP);
#if defined(HWCAP_ATOMICS)
		features.arm_lse = features.arm_lse || (hwcap & HWCAP_ATOMICS) != 0;
#endif
#if defined(HWCAP_LRCPC)
		features.arm_rcpc = features.arm_rcpc || (hwcap & HWCAP_LRCPC) != 0;
#endif
#elif defined(__x86_64__) || defined(_M_X64)
		features.x86_64_v3 = features.x86_64_v3 || detect_x86_64_v3();
#endif

		return features;
	}

	bool can_run_dispatch_table(const joblet_dispatch_table_t& table, const joblet_cpu_features_t& features) noexcept
	{
		return (!table.required_features.arm_lse || features.arm_lse)
			&& (!table.required_features.arm_rcpc || features.arm_rcpc)
			&& (!table.required_features.x86_64_v3 || features.x86_64_v3);
	}

	const joblet_dispatch_table_t& get_portable_dispatch_table(joblet_dispatch_topology_t topology) noexcept
	{
		if (topology == joblet_dispatch_topology_t::multi_domain)
			return joblet_impl::k_portable_multi_domain_dispatch_table;

		return joblet_impl::k_portable_dispatch_table;
	}

	const joblet_dispatch_table_t& get_fast_dispatch_table(joblet_dispatch_topology_t topology) noexcept
	{
		if (topology == joblet_dispatch_topology_t::multi_domain)
			return joblet_impl::k_fast_multi_domain_dispatch_table;

		return joblet_impl::k_fast_dispatch_table;
	}

	const joblet_dispatch_table_t& select_dispatch_table(const joblet_cpu_features_t& features, joblet_dispatch_topology_t topology) noexcept
	{
		const joblet_dispatch_table_t& fast_table = get_fast_dispatch_table(topology);

		if (can_run_dispatch_table(fast_table, features))
			return fast_table;

		return get_portable_dispatch_table(topology);
	}

	const joblet_dispatch_table_t& get_dispatch_table(joblet_dispatch_topology_t topology) noexcept
	{
		// Dynamic initializers in other translation units can call this function before
		// g_selected_dispatch_table runs. Static storage zero-initializes it to nullptr beforehand.
		const joblet_dispatch_table_t* selected = g_selected_dispatch_table;

		if (selected == nullptr) [[unlikely]]
		{
			static const joblet_dispatch_table_t* const s_selected = &select_dispatch_table(detect_cpu_features());
			selected = s_selected;
		}

		// Both topologies of one build require the same CPU features, so reuse the default tree
		// selection for the multi-domain table.
		if (topology == joblet_dispatch_topology_t::multi_domain)
			return selected == &joblet_impl::k_fast_dispatch_table ? joblet_impl::k_fast_multi_domain_dispatch_table : joblet_impl::k_portable_multi_domain_dispatch_table;

		return *selected;
	}
}
