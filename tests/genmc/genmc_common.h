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

// Shared tiny-tree setup and post-join checks for the GenMC model-check suite.
//
// Each test runs a small concurrent phase with pthread_create and pthread_join. After join, main()
// checks that no joblet stranded, no joblet returned twice, no free entry leaked, and every free
// slot stays reachable through the free masks.

// GenMC does not support dynamic-length llvm.memset intrinsics, and non-atomic writes before atomic
// accesses trigger an internal GenMC check. Tests place static_tree_t in zero-initialized static
// storage, so this zero-value no-op satisfies build()'s memset without non-atomic writes.
#if defined(JOBLET_GENMC)
#include <cstddef>
#include <cstdint>
#include <cstring>
#if defined(__APPLE__)
extern "C" inline void* memset(void* dst, int value, size_t count)
#else
extern "C" inline void* memset(void* dst, int value, size_t count) noexcept
#endif
{
	if (value == 0)
		return dst;

	unsigned char* bytes = static_cast<unsigned char*>(dst);
	const unsigned char byte_val = static_cast<unsigned char>(value);
	for (size_t i = 0; i < count; ++i)
		bytes[i] = byte_val;
	return dst;
}
#endif

#include <joblet/joblet_tree.h>

#include <cassert>
#include <cstdint>
#include <pthread.h>

// JOBLET_GENMC_SINGLE_SUBTREE=1 sets k_topology to single_subtree so root-tree tests also check the
// single-subtree topology. The tree clamps its subtree count to 1, so contexts 0 and 1 share it.
#ifndef JOBLET_GENMC_SINGLE_SUBTREE
#define JOBLET_GENMC_SINGLE_SUBTREE 0
#endif

// JOBLET_GENMC_MULTI_DOMAIN sets k_topology to multi_domain so three-level tests also check the
// four-level topology. Value 1 puts each subtree in its own domain so every publish and clear
// crosses the top level. Value 2 puts all subtrees in one domain so they share domain bits.
#ifndef JOBLET_GENMC_MULTI_DOMAIN
#define JOBLET_GENMC_MULTI_DOMAIN 0
#endif

static_assert(JOBLET_GENMC_SINGLE_SUBTREE == 0 || JOBLET_GENMC_MULTI_DOMAIN == 0, "a tiny tree has one topology");

namespace joblet_genmc
{
	inline constexpr joblet::joblet_tree_topology_t k_default_topology = JOBLET_GENMC_SINGLE_SUBTREE != 0
		? joblet::joblet_tree_topology_t::single_subtree
		: (JOBLET_GENMC_MULTI_DOMAIN != 0 ? joblet::joblet_tree_topology_t::multi_domain : joblet::joblet_tree_topology_t::single_domain);

	// Domain sizes for a multi-domain tree with num_subtrees subtrees; see JOBLET_GENMC_MULTI_DOMAIN.
	template<uint32_t num_subtrees>
	struct domain_layout_t
	{
		static_assert(num_subtrees >= 1 && num_subtrees <= 2, "the tiny trees hold one or two subtrees");

		static constexpr uint32_t k_num_domains = JOBLET_GENMC_MULTI_DOMAIN == 2 ? 1 : num_subtrees;

		// Only the first k_num_domains entries are read.
		static constexpr uint32_t k_sizes[2] = {
			JOBLET_GENMC_MULTI_DOMAIN == 2 ? num_subtrees : 1,
			1,
		};
	};

	struct genmc_job_t : joblet::joblet_t
	{
		uint32_t id = 0;
	};

	template<bool defer_clear, bool release_cache, bool relaxed_walk, bool idle_wake,
		uint32_t num_leaves = 2, uint32_t num_entries = 2,
		joblet::joblet_tree_topology_t topology = k_default_topology>
	struct tiny_settings_t : joblet::joblet_tree_settings_t
	{
		static constexpr bool k_defer_cached_leaf_clear = defer_clear;
		static constexpr bool k_free_entry_release_cache = release_cache;
		static constexpr bool k_relaxed_priority_walk = relaxed_walk;
		static constexpr bool k_idle_wake = idle_wake;
		static constexpr uint32_t k_num_leaf_nodes_per_subtree = num_leaves;
		static constexpr uint32_t k_num_joblets_per_leaf_node = num_entries;
		static constexpr joblet::joblet_tree_topology_t k_topology = topology;
	};

	// Static aligned buffer for joblet_tree_t::make. This avoids heap allocation and global
	// constructors so the tree lives in zero-initialized static storage.
	template<class tree_t, uint32_t num_subtrees>
	struct static_tree_t
	{
		static constexpr uint32_t k_num_subtrees = num_subtrees;

		// Clamp to k_max_subtrees because single_subtree always builds one subtree.
		static constexpr uint32_t k_capacity = (num_subtrees < tree_t::k_max_subtrees ? num_subtrees : tree_t::k_max_subtrees) * tree_t::k_num_joblets_per_subtree;

		static constexpr size_t calculate_buffer_size()
		{
			if constexpr (joblet::joblet_impl::k_is_multi_domain<typename tree_t::settings_type>)
				return tree_t::calculate_size(domain_layout_t<num_subtrees>::k_sizes, domain_layout_t<num_subtrees>::k_num_domains);
			else
				return tree_t::calculate_size(num_subtrees);
		}

		alignas(tree_t::k_buffer_alignment) uint8_t buffer[calculate_buffer_size()];
		tree_t* tree;

		void init()
		{
			if constexpr (joblet::joblet_impl::k_is_multi_domain<typename tree_t::settings_type>)
				tree = tree_t::make(buffer, sizeof(buffer), domain_layout_t<num_subtrees>::k_sizes, domain_layout_t<num_subtrees>::k_num_domains);
			else
				tree = tree_t::make(buffer, sizeof(buffer), num_subtrees);

			assert(tree != nullptr && tree->is_valid());
		}

		void shutdown()
		{
			tree_t::destroy(tree);
			tree = nullptr;
		}
	};

	inline void record_removed(joblet::joblet_t* raw_joblet, uint32_t& removed_mask)
	{
		if (raw_joblet == nullptr)
			return;

		const genmc_job_t* job = static_cast<const genmc_job_t*>(raw_joblet);
		const uint32_t bit = 1U << job->id;

		// Every joblet must return at most once.
		assert((removed_mask & bit) == 0);
		removed_mask |= bit;
	}

	// Drain all remaining work on one quiescent thread, verify that every expected joblet returned
	// once, flush both contexts, and refill to capacity to confirm every free slot stays reachable.
	template<class tree_t>
	inline void verify_quiescent_and_refill(tree_t& tree,
		typename tree_t::thread_context_t& drain_context,
		typename tree_t::thread_context_t& other_context,
		uint32_t expected_mask, uint32_t removed_mask, uint32_t capacity)
	{
		// Drain remaining joblets with no concurrent threads active.
		for (uint32_t attempt = 0; attempt < capacity + 8; ++attempt)
		{
			joblet::joblet_t* raw = tree.try_remove(drain_context);
			if (raw == nullptr)
				break;

			record_removed(raw, removed_mask);
		}

		// Confirm that every added joblet returned once.
		assert(removed_mask == expected_mask);

		drain_context.flush();
		other_context.flush();

		const auto empty_stats = tree.get_stats();
		assert(empty_stats.num_total_joblets == 0);
		assert(empty_stats.num_spilled_joblets == 0);
		assert(empty_stats.num_free_entries == capacity);

		// Refill to capacity to verify every free entry is reachable through the free masks. A
		// stranded free bit causes an early spill here.
		static constexpr uint32_t k_max_refill = 16;
		assert(capacity <= k_max_refill);

		genmc_job_t refill_jobs[k_max_refill];
		for (uint32_t i = 0; i < capacity; ++i)
		{
			refill_jobs[i].id = i;
			if constexpr (tree_t::settings_type::k_idle_wake)
				(void)tree.add(drain_context, refill_jobs[i], 0);
			else
				tree.add(drain_context, refill_jobs[i], 0);
		}

		drain_context.flush();

		const auto full_stats = tree.get_stats();
		assert(full_stats.num_total_joblets == capacity);
		assert(full_stats.num_spilled_joblets == 0);
		assert(full_stats.num_free_entries == 0);

		for (uint32_t i = 0; i < capacity; ++i)
		{
			joblet::joblet_t* raw = tree.try_remove(drain_context);
			assert(raw != nullptr);
		}

		drain_context.flush();

		const auto final_stats = tree.get_stats();
		assert(final_stats.num_total_joblets == 0);
		assert(final_stats.num_spilled_joblets == 0);
		assert(final_stats.num_free_entries == capacity);
	}
}
