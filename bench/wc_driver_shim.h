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

// Let the Work Contracts benchmark driver compile on macOS and Android so we can regenerate its
// multi-thread row in docs/benchmark.md. The driver depends only on Linux set_cpu_affinity outside
// the standard library.
//
// Pass this header with -include instead of a patch to the submodule so the submodule stays
// unmodified and results stay reproducible.
//
// On macOS, stub affinity because macOS has no pthread_setaffinity_np. Both sides run unpinned,
// which keeps the comparison fair.
//
// On Android, pin threads to match bench_utils.h. Work Contracts detect_cores() finds no SMT on a
// phone and passes each CPU index as an ordinal. CPU_SET maps that ordinal through
// android_pinned_cpu() so both sides use the same cores. Replace pthread_setaffinity_np with a
// macro because bionic declares it from API 36 and a second declaration would conflict.

#include <pthread.h>

#include <cstddef>

#if defined(__ANDROID__)
	#include <sched.h>

	#include "bench_android_topology.h"

	#undef CPU_SET
	#define CPU_SET(cpu, set) CPU_SET_S(joblet_bench::android_pinned_cpu(static_cast<uint32_t>(cpu)), sizeof(cpu_set_t), set)

	// The driver pins only the current thread, which pid 0 selects.
	inline int joblet_wc_set_affinity(pthread_t, size_t size, const cpu_set_t* set)
	{
		return sched_setaffinity(0, size, set);
	}

	#define pthread_setaffinity_np joblet_wc_set_affinity
#else
	using cpu_set_t = unsigned long;

	#define CPU_ZERO(set) (*(set) = 0)
	#define CPU_SET(cpu, set) ((void)(cpu), (void)(set))

	inline int pthread_setaffinity_np(pthread_t, size_t, const cpu_set_t*)
	{
		return -1;	// The driver treats any non-zero return as unpinned and continues.
	}
#endif
