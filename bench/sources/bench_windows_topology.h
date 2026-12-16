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

// Windows CPU topology and pin order. This header is separate from bench_utils.h so this suite and
// the Work Contracts driver (wc_ref) share the exact same core order. Both bench_utils.h and
// bench/wc_driver_shim_win/pthread.h include it.
//
// Keep this header free of joblet and Google Benchmark dependencies so wc_ref can include it.

#include <cstdint>
#include <vector>

#if defined(_WIN32)
	#define WIN32_LEAN_AND_MEAN
	#define NOMINMAX
	#include <windows.h>
#endif

namespace joblet_bench
{
#if defined(_WIN32)
	// Return one affinity mask per physical core, with one bit per SMT logical processor. Cache the
	// result once because topology does not change and GetLogicalProcessorInformationEx is expensive.
	inline const std::vector<uint64_t>& windows_physical_core_masks()
	{
		static const std::vector<uint64_t> masks = []()
		{
			std::vector<uint64_t> result;
			DWORD length = 0;
			GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &length);
			if (length == 0)
				return result;

			std::vector<uint8_t> buffer(length);
			auto* base = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buffer.data());
			if (!GetLogicalProcessorInformationEx(RelationProcessorCore, base, &length))
				return result;

			size_t offset = 0;
			while (offset < length)
			{
				auto* entry = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buffer.data() + offset);
				if (entry->Relationship == RelationProcessorCore && entry->Processor.GroupCount > 0)
					result.push_back(static_cast<uint64_t>(entry->Processor.GroupMask[0].Mask));
				offset += entry->Size;
			}
			return result;
		}();
		return masks;
	}

	// Return one affinity mask per L3 cache (one CCX on Zen+). The steal tiers in bm_task_graph_steal
	// use these masks; windows_pin_order does not.
	inline const std::vector<uint64_t>& windows_l3_cache_masks()
	{
		static const std::vector<uint64_t> masks = []()
		{
			std::vector<uint64_t> result;

			DWORD length = 0;
			GetLogicalProcessorInformationEx(RelationCache, nullptr, &length);
			if (length == 0)
				return result;

			std::vector<uint8_t> buffer(length);
			auto* base = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buffer.data());
			if (!GetLogicalProcessorInformationEx(RelationCache, base, &length))
				return result;

			size_t offset = 0;
			while (offset < length)
			{
				auto* entry = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buffer.data() + offset);
				if (entry->Relationship == RelationCache && entry->Cache.Level == 3)
					result.push_back(static_cast<uint64_t>(entry->Cache.GroupMask.Mask));
				offset += entry->Size;
			}

			return result;
		}();

		return masks;
	}

	// Flatten the per-core masks so threads fill every physical core before any core takes a second
	// SMT thread. This matches the Linux one-thread-per-physical-core rule and aligns multiples of
	// cores-per-CCX (four on Threadripper 2950X) with CCX boundaries.
	inline const std::vector<uint32_t>& windows_pin_order()
	{
		static const std::vector<uint32_t> order = []()
		{
			std::vector<uint32_t> result;
			const std::vector<uint64_t>& cores = windows_physical_core_masks();

			uint32_t max_ways = 0;
			for (uint64_t mask : cores)
			{
				uint32_t ways = 0;
				for (uint64_t bits = mask; bits != 0; bits &= (bits - 1))
					++ways;
				max_ways = ways > max_ways ? ways : max_ways;
			}

			for (uint32_t level = 0; level < max_ways; ++level)
			{
				for (uint64_t mask : cores)
				{
					uint32_t seen = 0;
					for (uint32_t bit = 0; bit < 64; ++bit)
					{
						if (((mask >> bit) & 1) == 0)
							continue;
						if (seen == level)
						{
							result.push_back(bit);
							break;
						}
						++seen;
					}
				}
			}
			return result;
		}();
		return order;
	}
#endif
}
