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

#include "benchmark.impl.h"
#include "bench_utils.h"

#include <joblet/joblet_utils.h>

#include <cstdio>
#include <string>

#ifdef _WIN32
	#include <conio.h>

	extern "C" __declspec(dllimport) int __stdcall IsDebuggerPresent();
#endif

#if defined(__ANDROID__)
	#include <string>
	#include <sys/system_properties.h>
	#include <time.h>
	#include <unistd.h>
#endif

// Return the instruction set level of this binary so bench/report.py and bench/regen.py can verify
// that results match the declared target.
//
// Read compiler macros instead of CMake options so direct builds report the actual target and flag
// mismatches surface here. The returned names match make.py -isa. An MSVC baseline build still uses
// POPCNT via <bit> dispatch on __isa_available at run time. A clang-cl baseline build uses a
// software fallback.
static const char* get_isa_level()
{
#if defined(__aarch64__) || defined(_M_ARM64)
	return "n/a";		// Arm64 has no x86 ISA levels.
#elif defined(__AVX2__)
	return "v3";
#elif defined(__POPCNT__) || defined(__AVX__)
	return "v2";
#else
	return "baseline";
#endif
}

#if defined(__ANDROID__)
static double get_clock_seconds(clockid_t clock)
{
	timespec now = {};
	clock_gettime(clock, &now);
	return double(now.tv_sec) + double(now.tv_nsec) * 1.0e-9;
}
#endif

// Return the Arm64 architecture features enabled by the compiler. The NDK default target omits LSE
// and RCpc, and both change code generation. Read compiler macros for the same reason as
// get_isa_level.
static std::string get_arm_target()
{
#if defined(__aarch64__)
	std::string target = "armv" + std::to_string(__ARM_ARCH);
	#if defined(__ARM_FEATURE_ATOMICS)
		target += "+lse";
	#endif
	#if defined(__ARM_FEATURE_RCPC)
		target += "+rcpc";
	#endif
	return target;
#else
	return "n/a";
#endif
}

int main(int argc, char* argv[])
{
	benchmark::Initialize(&argc, argv);

	// Record build metadata in the JSON context for bench/report.py and bench/regen.py.
	// Read the walk mode from the tree settings instead of a macro.
	benchmark::AddCustomContext("joblet_isa", get_isa_level());
	benchmark::AddCustomContext("joblet_arm_target", get_arm_target());
	benchmark::AddCustomContext("joblet_relaxed_walk", std::to_string(int(joblet_bench::bench_settings_t::k_relaxed_priority_walk)));

#if defined(__ANDROID__)
	// Record device metadata that the host cannot query, so bench/report.py can print it above tables.
	char model[PROP_VALUE_MAX] = {};
	__system_property_get("ro.product.model", model);
	benchmark::AddCustomContext("joblet_machine", model);
	benchmark::AddCustomContext("joblet_cache_line", std::to_string(sysconf(_SC_LEVEL1_DCACHE_LINESIZE)));

	// Measure device suspend time for bench/device.py. CLOCK_BOOTTIME advances while the device
	// suspends, whereas CLOCK_MONOTONIC stops. A suspend does not fail a timed window, but it makes
	// the window report almost no work. See bench/sleep_guard.py.
	const double boottime_start = get_clock_seconds(CLOCK_BOOTTIME);
	const double monotonic_start = get_clock_seconds(CLOCK_MONOTONIC);
#endif

	benchmark::RunSpecifiedBenchmarks();

#if defined(__ANDROID__)
	const double boottime_seconds = get_clock_seconds(CLOCK_BOOTTIME) - boottime_start;
	const double monotonic_seconds = get_clock_seconds(CLOCK_MONOTONIC) - monotonic_start;
	const double slept_seconds = boottime_seconds > monotonic_seconds ? boottime_seconds - monotonic_seconds : 0.0;

	// Write the guard file to the current directory where bench/device.py reads it. A shell process
	// has no foreground state, so deactivations stays 0 for the shared reader.
	if (FILE* guard = std::fopen("joblet_run_guard.json", "w"))
	{
		std::fprintf(guard, "{\"slept_seconds\": %.3f, \"deactivations\": 0}\n", slept_seconds);
		std::fclose(guard);
	}
#endif

#ifdef _WIN32
	if (IsDebuggerPresent())
	{
		std::printf("Press any key to continue...\n");
		while (_kbhit() == 0);
	}
#endif

	return 0;
}
