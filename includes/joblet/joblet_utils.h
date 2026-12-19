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

#include "joblet/impl/joblet_error.h"

#include <cstddef>
#include <cstdint>
#include <new>	// For hardware_destructive_interference_size

// Portable force-inline attribute.
#if defined(__GNUC__) || defined(__clang__)
	#define JOBLET_FORCE_INLINE __attribute__((always_inline)) inline
#elif defined(_MSC_VER)
	#define JOBLET_FORCE_INLINE __forceinline
#else
	#define JOBLET_FORCE_INLINE inline
#endif

// Portable no-inline attribute.
#if defined(__GNUC__) || defined(__clang__)
	#define JOBLET_FORCE_NOINLINE __attribute__((noinline))
#elif defined(_MSC_VER)
	#define JOBLET_FORCE_NOINLINE __declspec(noinline)
#else
	#define JOBLET_FORCE_NOINLINE
#endif

// Portable cold-function attribute to keep error paths out of hot code.
#if defined(__GNUC__) || defined(__clang__)
	#define JOBLET_COLD __attribute__((cold))
#else
	#define JOBLET_COLD
#endif

// Portable no_unique_address attribute so empty members take zero space.
// On the Microsoft ABI, MSVC ignores [[no_unique_address]] and clang-cl rejects it under -Werror.
// Both compilers honor [[msvc::no_unique_address]] (VS 2019 16.9+).
#if defined(_MSC_VER)
	#define JOBLET_NO_UNIQUE_ADDRESS [[msvc::no_unique_address]]
#else
	#define JOBLET_NO_UNIQUE_ADDRESS [[no_unique_address]]
#endif

// Helper to build a _Pragma string from a macro argument.
#define JOBLET_PRAGMA(pragma_text) _Pragma(#pragma_text)

// Legacy build macros replaced by joblet_tree_settings_t (see joblet_tree_settings.h).
// Reject them at compile time so stale build flags cannot silently produce the wrong configuration.
#if defined(JOBLET_FREE_ENTRY_RELEASE_CACHE)
	#error "JOBLET_FREE_ENTRY_RELEASE_CACHE is not a macro any more: hide joblet_tree_settings_t::k_free_entry_release_cache in a derived settings struct and pass it to joblet_tree_t"
#endif
#if defined(JOBLET_FREE_ENTRY_CACHE_BY_POINTER)
	#error "JOBLET_FREE_ENTRY_CACHE_BY_POINTER is not a macro any more: hide joblet_tree_settings_t::k_free_entry_cache_by_pointer in a derived settings struct and pass it to joblet_tree_t"
#endif
#if defined(JOBLET_DEFER_CACHED_LEAF_CLEAR)
	#error "JOBLET_DEFER_CACHED_LEAF_CLEAR is not a macro any more: hide joblet_tree_settings_t::k_defer_cached_leaf_clear in a derived settings struct and pass it to joblet_tree_t"
#endif
#if defined(JOBLET_SPLIT_DRAIN)
	#error "JOBLET_SPLIT_DRAIN is not a macro any more: hide joblet_tree_settings_t::k_split_drain in a derived settings struct and pass it to joblet_tree_t"
#endif
#if defined(JOBLET_RELAXED_PRIORITY_WALK)
	#error "JOBLET_RELAXED_PRIORITY_WALK is not a macro any more: hide joblet_tree_settings_t::k_relaxed_priority_walk in a derived settings struct and pass it to joblet_tree_t"
#endif
#if defined(JOBLET_VALIDATE_CONTEXT)
	#error "JOBLET_VALIDATE_CONTEXT is not a macro any more: hide joblet_tree_settings_t::k_validate_context in a derived settings struct and pass it to joblet_tree_t"
#endif
#if defined(JOBLET_BOOST_SPILLED_FIRST_PERIOD)
	#error "JOBLET_BOOST_SPILLED_FIRST_PERIOD is not a macro any more: hide joblet_tree_settings_t::k_boost_spilled_first_period in a derived settings struct and pass it to joblet_tree_t"
#endif

// Build switches that stay macros because template settings cannot express them:
// - JOBLET_PACK_DESCENT_ARGS depends on the target ABI and changes private function signatures.
// - JOBLET_CASCADE_STATS and JOBLET_EVICTION_STATS are diagnostic-only build switches that alter
//   shared node layouts and add hot-path counters.
// - JOBLET_FORCE_* and JOBLET_PRAGMA wrap compiler attributes and pragmas.

/// Packs subtree index and priority into one 32-bit argument for drain calls when set to 1.
///
/// The descent passes six values to the drain (including this). AArch64 (8 register args) and
/// System V x86-64 (6 register args) fit without stack spills. Win64 x86-64 passes only 4 register
/// args, which would force a stack frame onto try_remove. A packed argument reduces the call
/// to 4 args so try_remove stays frameless and tail-calls into the drain (see docs/details/descent_and_tail_calls.md).
///
/// Default: 1 on Win64 x86-64, 0 elsewhere (AArch64 keeps the unpacked subtree reference).
#if !defined(JOBLET_PACK_DESCENT_ARGS)
	#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
		#define JOBLET_PACK_DESCENT_ARGS 1
	#else
		#define JOBLET_PACK_DESCENT_ARGS 0
	#endif
#endif

// Portable full loop-unroll pragma placed on the line above a loop.
// Clang ignores count and unrolls in full; GCC requires a concrete integer count; MSVC has no pragma.
#if defined(__clang__)
	#define JOBLET_FORCE_UNROLL(count) JOBLET_PRAGMA(clang loop unroll(full))
#elif defined(__GNUC__)
	#define JOBLET_FORCE_UNROLL(count) JOBLET_PRAGMA(GCC unroll count)
#else
	#define JOBLET_FORCE_UNROLL(count)
#endif

namespace joblet
{
	/// Aligns a pointer up to alignment (must be a power of 2).
	template<typename T>
	inline T* align_to(T* value, size_t alignment)
	{
		return reinterpret_cast<T*>((reinterpret_cast<intptr_t>(value) + (alignment - 1)) & ~(alignment - 1));
	}

	/// Aligns an integer up to alignment (must be a power of 2); constexpr for calculate_size().
	template<typename T>
	constexpr T align_to(T value, size_t alignment)
	{
		return static_cast<T>((static_cast<size_t>(value) + (alignment - 1)) & ~(alignment - 1));
	}

	/// Minimum false-sharing alignment in bytes.
	/// Many CPUs (such as AMD Zen+) prefetch adjacent 64-byte cache-line pairs, so 128 bytes
	/// protects hot structures even when the compiler targets a generic CPU.
	inline constexpr size_t k_min_false_sharing_size = 128;

#if defined(__cpp_lib_hardware_interference_size)
	// Suppress GCC's -Winterference-size warning in this public header so callers with -Werror
	// do not fail. joblet builds from source with the caller's toolchain and flags, so both sides
	// agree on layout. Guarded for GCC only because Clang rejects the unknown warning name.
#if defined(__GNUC__) && !defined(__clang__)
	#pragma GCC diagnostic push
	#pragma GCC diagnostic ignored "-Winterference-size"
#endif

	/// Alignment in bytes to separate hot objects onto distinct cache-line regions.
	inline constexpr size_t k_false_sharing_size = std::hardware_destructive_interference_size > k_min_false_sharing_size
		? std::hardware_destructive_interference_size
		: k_min_false_sharing_size;

#if defined(__GNUC__) && !defined(__clang__)
	#pragma GCC diagnostic pop
#endif
#else
	/// Alignment in bytes to separate hot objects onto distinct cache-line regions.
	inline constexpr size_t k_false_sharing_size = k_min_false_sharing_size;
#endif

	namespace joblet_impl
	{
		// Maximum priority count supported by joblet_tree_t.
		//
		// A leaf packs one 8-byte work mask per priority plus one 8-byte free mask into one
		// k_min_false_sharing_size (128-byte) line, which limits the count to 15. The spilled
		// subtree masks follow the same limit. Placed here because GCC's JOBLET_FORCE_UNROLL
		// requires a non-dependent constant.
		inline constexpr uint32_t k_max_priorities = 15;

		// Highest priority index that boost_n() can raise.
		// boost_n() never raises into priority 0, so priority 1 stays fixed and trees with fewer
		// than 3 priorities omit boost_n(). Placed here for the requires clause on boost_n().
		inline constexpr uint32_t k_first_boosted_priority = 2;
	}
}
