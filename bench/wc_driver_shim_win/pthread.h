#pragma once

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

// Windows counterpart to bench/wc_driver_shim.h for the Work Contracts benchmark driver. See
// sched.h in this directory for why this file is a stub header on wc_ref's include path.
//
// Unlike the macOS shim, this shim pins threads. On Windows, bench_utils.h pins joblet workers one
// thread per physical core, so an unpinned rival would measure thread placement instead of the
// scheduler.
//
// On Linux, detect_cores() reads /sys topology and passes one logical CPU per physical core. On
// Windows, that read fails and the driver passes a bare ordinal from 0 to N - 1. CPU_SET maps that
// ordinal through windows_pin_order() so both sides pin to the same physical cores.

#include <cstddef>

#include "bench_windows_topology.h"

// The driver pins only the current thread, so a pseudo-handle is sufficient.
using pthread_t = void*;

// Support up to 64 logical processors (one Windows processor group). Wider systems require
// group-aware affinity calls, which the driver cannot express.
using cpu_set_t = unsigned long long;

#define CPU_ZERO(set) (*(set) = 0)

// Map the ordinal to a logical processor, or fall back to the raw ordinal if the topology query fails.
#define CPU_SET(cpu, set) (*(set) |= (1ull << joblet_bench::wc_shim_logical_processor(static_cast<uint32_t>(cpu))))

namespace joblet_bench
{
	inline uint32_t wc_shim_logical_processor(uint32_t ordinal)
	{
		const std::vector<uint32_t>& order = windows_pin_order();
		if (order.empty())
			return ordinal & 63u;

		return order[ordinal % static_cast<uint32_t>(order.size())] & 63u;
	}
}

inline pthread_t pthread_self()
{
	return nullptr;	// Passed only to pthread_setaffinity_np below, which pins the current thread.
}

// Return 0 on success. The driver treats any non-zero return as unpinned and continues.
inline int pthread_setaffinity_np(pthread_t, size_t, const cpu_set_t* set)
{
	if (set == nullptr || *set == 0)
		return -1;

	const DWORD_PTR previous = SetThreadAffinityMask(GetCurrentThread(), static_cast<DWORD_PTR>(*set));
	return previous != 0 ? 0 : -1;
}
