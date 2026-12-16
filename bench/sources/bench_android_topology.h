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

// Android CPU topology and pin order. This header is separate from bench_utils.h so this suite and
// the Work Contracts driver (wc_ref) share the exact same core order. Both bench_utils.h and
// bench/wc_driver_shim.h include it.
//
// Mobile SoCs have heterogeneous cores, and the OS scheduler moves unpinned threads between them.
// Pin each worker to one core so a thread count selects the same cores in every round.
//
// Keep this header free of joblet and Google Benchmark dependencies so wc_ref can include it.

#include <cstdint>
#include <vector>

#if defined(__ANDROID__)
	#include <algorithm>
	#include <cstdio>
	#include <sched.h>
	#include <unistd.h>
#endif

namespace joblet_bench
{
#if defined(__ANDROID__)
	// Read the kernel capacity of one logical CPU, or fall back to its maximum frequency. Return 0
	// if neither file is readable so the CPU stays in order.
	inline uint32_t android_cpu_capacity(uint32_t cpu)
	{
		const char* const paths[] = { "cpu_capacity", "cpufreq/cpuinfo_max_freq" };
		for (const char* path : paths)
		{
			char filename[96];
			std::snprintf(filename, sizeof(filename), "/sys/devices/system/cpu/cpu%u/%s", cpu, path);

			if (FILE* file = std::fopen(filename, "r"))
			{
				unsigned long value = 0;
				const bool is_read = std::fscanf(file, "%lu", &value) == 1;
				std::fclose(file);
				if (is_read)
					return static_cast<uint32_t>(value);
			}
		}
		return 0;
	}

	// Cache the capacity of every logical CPU once because it does not change during a run.
	inline const std::vector<uint32_t>& android_cpu_capacities()
	{
		static const std::vector<uint32_t> capacities = []()
		{
			std::vector<uint32_t> result;
			const long num_cpus = sysconf(_SC_NPROCESSORS_CONF);
			for (long cpu = 0; cpu < num_cpus; ++cpu)
				result.push_back(android_cpu_capacity(static_cast<uint32_t>(cpu)));
			return result;
		}();
		return capacities;
	}

	// Sort CPUs from highest to lowest capacity, with CPU index as tie-breaker. Each added thread
	// takes the fastest available core (on Pixel 9: X4, then three A720, then four A520).
	inline const std::vector<uint32_t>& android_pin_order()
	{
		static const std::vector<uint32_t> order = []()
		{
			const std::vector<uint32_t>& capacities = android_cpu_capacities();

			std::vector<uint32_t> result;
			for (uint32_t cpu = 0; cpu < capacities.size(); ++cpu)
				result.push_back(cpu);

			std::stable_sort(result.begin(), result.end(), [&capacities](uint32_t lhs, uint32_t rhs)
				{
					return capacities[lhs] > capacities[rhs];
				});
			return result;
		}();
		return order;
	}

	// Return the logical CPU for the given pin-order ordinal.
	inline uint32_t android_pinned_cpu(uint32_t ordinal)
	{
		const std::vector<uint32_t>& order = android_pin_order();
		return order.empty() ? ordinal : order[ordinal % static_cast<uint32_t>(order.size())];
	}

	// Pin the current thread to one logical CPU. Use sched_setaffinity with pid 0 because bionic
	// provides pthread_setaffinity_np only from API 36.
	inline bool android_pin_calling_thread(uint32_t cpu)
	{
		cpu_set_t set;
		CPU_ZERO(&set);
		CPU_SET(cpu, &set);
		return sched_setaffinity(0, sizeof(set), &set) == 0;
	}
#endif
}
