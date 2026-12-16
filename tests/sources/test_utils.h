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

// Enable extern template mode so each test executable compiles joblet_test::tree_t once in
// test_tree_instantiation.cpp. Test files that instantiate other tree types define
// JOBLET_EXTERN_TEMPLATE_IMPL before they include this header.
#define JOBLET_EXTERN_TEMPLATE
#include <joblet/joblet_tree.h>

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <new>

#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
	#define JOBLET_TEST_CAN_FORK 1
	#include <cerrno>
	#include <cstdio>
	#include <fcntl.h>
	#include <sys/resource.h>
	#include <sys/wait.h>
	#include <unistd.h>
#else
	#define JOBLET_TEST_CAN_FORK 0
#endif

namespace joblet_test
{
	// Default tree settings for the test suite. Each test variant in tests/main_generic/CMakeLists.txt
	// defines one JOBLET_TEST_<SETTING> macro to override a single setting. Any setting without a macro
	// keeps its platform default.
	struct test_settings_t : joblet::joblet_tree_settings_t
	{
#if defined(JOBLET_TEST_FREE_ENTRY_RELEASE_CACHE)
		static constexpr bool k_free_entry_release_cache = JOBLET_TEST_FREE_ENTRY_RELEASE_CACHE != 0;
#endif
#if defined(JOBLET_TEST_FREE_ENTRY_CACHE_BY_POINTER)
		static constexpr bool k_free_entry_cache_by_pointer = JOBLET_TEST_FREE_ENTRY_CACHE_BY_POINTER != 0;
#endif
#if defined(JOBLET_TEST_DEFER_CACHED_LEAF_CLEAR)
		static constexpr bool k_defer_cached_leaf_clear = JOBLET_TEST_DEFER_CACHED_LEAF_CLEAR != 0;
#endif
#if defined(JOBLET_TEST_SPLIT_DRAIN)
		static constexpr bool k_split_drain = JOBLET_TEST_SPLIT_DRAIN != 0;
#endif
#if defined(JOBLET_TEST_RELAXED_PRIORITY_WALK)
		static constexpr bool k_relaxed_priority_walk = JOBLET_TEST_RELAXED_PRIORITY_WALK != 0;
#endif
#if defined(JOBLET_TEST_VALIDATE_CONTEXT)
		static constexpr bool k_validate_context = JOBLET_TEST_VALIDATE_CONTEXT != 0;
#endif
#if defined(JOBLET_TEST_BOOST_SPILLED_FIRST_PERIOD)
		static constexpr uint32_t k_boost_spilled_first_period = JOBLET_TEST_BOOST_SPILLED_FIRST_PERIOD;
#endif
#if defined(JOBLET_TEST_NUM_LEAF_NODES_PER_SUBTREE)
		static constexpr uint32_t k_num_leaf_nodes_per_subtree = JOBLET_TEST_NUM_LEAF_NODES_PER_SUBTREE;
#endif
	};

	// Catch2 v2 cannot skip a test case at run time, so setting-specific tests guard themselves with
	// these macros. Static assertions verify that the macros match test_settings_t.
#if defined(JOBLET_TEST_VALIDATE_CONTEXT) && JOBLET_TEST_VALIDATE_CONTEXT == 0
	#define JOBLET_TEST_TRAPS_INVALID_CONTEXT 0
#else
	#define JOBLET_TEST_TRAPS_INVALID_CONTEXT 1
#endif
#if defined(JOBLET_TEST_FREE_ENTRY_RELEASE_CACHE) && JOBLET_TEST_FREE_ENTRY_RELEASE_CACHE == 0
	#define JOBLET_TEST_HAS_RELEASE_CACHE 0
#else
	#define JOBLET_TEST_HAS_RELEASE_CACHE 1
#endif

	static_assert(test_settings_t::k_validate_context == (JOBLET_TEST_TRAPS_INVALID_CONTEXT != 0),
		"JOBLET_TEST_TRAPS_INVALID_CONTEXT has to follow the k_validate_context setting");
	static_assert(test_settings_t::k_free_entry_release_cache == (JOBLET_TEST_HAS_RELEASE_CACHE != 0),
		"JOBLET_TEST_HAS_RELEASE_CACHE has to follow the k_free_entry_release_cache setting");

	using tree_t = joblet::joblet_tree_t<4, test_settings_t>;
	using thread_context_t = tree_t::thread_context_t;
	using boost_context_t = tree_t::boost_context_t;
	using tree_stats_t = tree_t::tree_stats_t;

	// Aligned storage for tree_t::make. Tests use this buffer to destroy a tree and construct a new one
	// at the same address to verify context safety across tree lifetimes.
	class tree_buffer_t
	{
	public:
		explicit tree_buffer_t(size_t size)
			: m_data(::operator new(size, std::align_val_t(tree_t::k_buffer_alignment)))
			, m_size(size)
		{
		}

		~tree_buffer_t() { ::operator delete(m_data, std::align_val_t(tree_t::k_buffer_alignment)); }

		tree_buffer_t(const tree_buffer_t&) = delete;
		tree_buffer_t& operator=(const tree_buffer_t&) = delete;

		void* data() const { return m_data; }
		size_t size() const { return m_size; }

	private:
		void* m_data;
		size_t m_size;
	};

	static constexpr uint32_t k_num_priorities = tree_t::k_num_priorities;

	// General tests use a joblet count well below one subtree capacity so they stay on the normal
	// add and remove paths. Tests that fill or overflow a subtree compute counts from the tree constants.
	static constexpr uint32_t k_num_test_joblets_per_priority = 500;
	static constexpr uint32_t k_num_test_joblets = k_num_priorities * k_num_test_joblets_per_priority;

	// Capacity constants from tree_t for tests that fill subtrees or trigger spills exactly.
	static constexpr uint32_t k_num_joblets_per_subtree = tree_t::k_num_joblets_per_subtree;
	static constexpr uint32_t k_max_subtrees = tree_t::k_max_subtrees;

	// Total slot capacity across all subtrees in the tree.
	static inline uint32_t tree_capacity(const tree_stats_t& stats)
	{
		return stats.num_subtrees * k_num_joblets_per_subtree;
	}

	// Count every slot that is either free or occupied by a non-spilled joblet.
	// This value must equal tree_capacity(stats) whenever all contexts have flushed. A mismatch catches
	// double allocations or leaked slots immediately. Both helpers return counts so a failed CHECK
	// prints the exact numbers.
	static inline uint32_t num_accounted_entries(const tree_stats_t& stats)
	{
		return stats.num_free_entries + stats.num_total_joblets - stats.num_spilled_joblets;
	}

	// Flush the given contexts and return the tree statistics.
	// A context caches free entries between operations, and those entries do not appear in tree stats
	// until flush returns them. Flush only at measurement points so tests still exercise the cache.
	static inline tree_stats_t flushed_stats(const tree_t& tree,
		std::initializer_list<thread_context_t*> contexts)
	{
		for (thread_context_t* context : contexts)
			context->flush();

		return tree.get_stats();
	}

#if JOBLET_TEST_CAN_FORK
	// Run fn in a forked child process and return true if the child terminates from a fatal signal
	// such as a trap or assert. Call this helper from single-threaded tests only.
	template<class fn_t>
	static inline bool terminates_with_trap(fn_t&& fn)
	{
		std::fflush(nullptr);
		const pid_t pid = fork();
		if (pid < 0)
			return false;

		if (pid == 0)
		{
			const rlimit core_limit{ 0, 0 };
			setrlimit(RLIMIT_CORE, &core_limit);

			const int dev_null = open("/dev/null", O_WRONLY);
			if (dev_null >= 0)
			{
				dup2(dev_null, STDERR_FILENO);
				close(dev_null);
			}

			fn();
			_exit(0);
		}

		int status = 0;
		while (waitpid(pid, &status, 0) < 0)
		{
			if (errno != EINTR)
				return false;
		}

		return WIFSIGNALED(status);
	}
#endif
}

JOBLET_EXTERN_TREE(4, joblet_test::test_settings_t);
