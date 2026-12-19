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

// Included only once from joblet_tree.h, after the tree class is complete

#include "joblet/impl/joblet_bias.h"
#include "joblet/joblet_utils.h"

#include <atomic>
#include <bit>
#include <cstdlib>	// abort in invalid_context_trap
#include <cstring>	// memset
#include <new>	// aligned operator new and placement new in make

#if defined(_MSC_VER) && !defined(__clang__) && !defined(JOBLET_GENMC) && (defined(_M_X64) || defined(_M_ARM64))
	#include <intrin.h>	// For _mm_lfence / __isb in root_clear_pause
#endif

// Core protocols and invariants live in docs/details/:
//  * Publishing and unconditional parent writes: docs/details/work_mask_invariant.md
//  * Single-bit reservation and acquire order:   docs/details/reservation_memory_order.md
//  * Tail calls and Win64 argument packing:      docs/details/descent_and_tail_calls.md
//  * Multi-domain topology:                      docs/details/multi_domain_tree.md
//  * Priority narrowing casts:                   docs/details/template_parameters.md

namespace joblet
{
	namespace joblet_impl
	{
		// Sentinel for a failed allocation; 0 is a valid entry index
		inline constexpr uint32_t k_invalid_entry_index = ~0U;

		// Bit shift for the initial priority inside the packed masked-walk word; low 16 bits hold the priority mask.
		// See docs/details/masked_removal.md.
		inline constexpr uint32_t k_masked_priority_shift = 16;

		static_assert(k_max_priorities <= k_masked_priority_shift, "a mask of priorities must fit in half of the word");

		// Maximum removals in one leaf before the descent manually steps its leaf lane.
		//
		// The leaf lane normally steps when the joblet lane carries out of the last entry.
		// If another thread takes the last entry, the scan wraps inside the same leaf and never
		// carries. This count bounds residency in one leaf and does not trigger on wraps:
		//  * A step on a wrap moves a thread out of a contended leaf and multiplies retries.
		//  * A global count across all leaves can fire inside the same full leaf on every lap
		//    and starve its upper entries.
		// Reset the count when the bias reaches joblet lane 0 (after a carry or a manual step).
		// 128 and 1024 measure identically; 128 gives tighter fairness.
		inline constexpr uint32_t k_max_leaf_residency = 128;

		// Thresholds and cap for bulk steals. See docs/details/bulk_steal.md.
		inline constexpr uint32_t k_bulk_steal_min_leaves = 8;
		inline constexpr uint32_t k_bulk_steal_min_joblets = 8;
		inline constexpr uint32_t k_bulk_steal_max_joblets = 32;

		// Returns true if mask has at least num_bits set bits.
		// Uses lowest-bit clears instead of std::popcount because baseline x86-64 lacks POPCNT,
		// and num_bits is a compile-time constant so this unrolls into a short blsr chain.
		JOBLET_FORCE_INLINE bool has_at_least_bits(uint64_t mask, uint32_t num_bits)
		{
			JOBLET_ASSERT(num_bits != 0, "num_bits must not be zero");

			for (uint32_t index = 1; index < num_bits; ++index)
				mask &= mask - 1;

			return mask != 0;
		}

		// Sets bits that the caller exclusively owns using fetch_add and returns the previous word.
		// Call only for owned leaf work/free bits (never parent masks). See docs/details/descent_and_tail_calls.md.
		JOBLET_FORCE_INLINE uint64_t fetch_set_owned_bits(std::atomic<uint64_t>& word, uint64_t owned_bits, std::memory_order order)
		{
			const uint64_t old_word = word.fetch_add(owned_bits, order);

			JOBLET_ASSERT((old_word & owned_bits) == 0, "a bit the caller owns cannot already be set");

			return old_word;
		}

		// Serializes the core briefly after a contended root mask clear or restore.
		//
		// On x86-64, lfence drains dispatch; pause (~5 cycles on Zen+) does not serialize dispatch and
		// recovers almost none of the gain. On AArch64, isb flushes the pipeline while yield acts as a
		// no-op on Apple silicon. Under JOBLET_GENMC and on other architectures, this is a no-op.
		JOBLET_FORCE_INLINE void root_clear_pause()
		{
#if defined(JOBLET_GENMC)
			// Model checker does not execute architecture barriers
#elif defined(__clang__) || defined(__GNUC__)
	#if defined(__x86_64__) || defined(_M_X64)
			__builtin_ia32_lfence();
	#elif defined(__aarch64__) || defined(_M_ARM64)
			__asm__ __volatile__("isb" ::: "memory");
	#endif
#elif defined(_MSC_VER)
	#if defined(_M_X64)
			_mm_lfence();
	#elif defined(_M_ARM64)
			__isb(_ARM64_BARRIER_SY);
	#endif
#endif
		}

		// Cold trap for a context that is not bound to this tree.
		// Not marked [[noreturn]] so hot callers tail-jump here and open no stack frame
		// (Win64 SEH adds a prologue for non-tail calls). On GCC, noipa stops IPA from a
		// noreturn deduction on __builtin_trap().
		// Parameterized on settings_t so multi-ISA units with anonymous-namespace settings keep
		// internal linkage and export no weak symbols.
		// Debug builds assert first; release builds trap immediately so state is never corrupt.
		template<class return_t = void, class settings_t = joblet_tree_settings_t>
		inline JOBLET_FORCE_NOINLINE JOBLET_COLD
#if defined(__GNUC__) && !defined(__clang__)
		__attribute__((noipa))
#endif
		return_t invalid_context_trap()
		{
			JOBLET_ASSERT(false, "the context is not bound to this tree");
#if defined(__GNUC__) || defined(__clang__)
			__builtin_trap();
#else
			std::abort();
#endif
		}

#if defined(JOBLET_HAS_ASSERT_CHECKS)
		// Returns a monotonic non-zero generation ID for each joblet_tree_t instance.
		// Inline so every translation unit and every tree instantiation shares one counter.
		inline uint64_t next_tree_generation()
		{
			static std::atomic<uint64_t> s_next_generation{1};
			return s_next_generation.fetch_add(1, std::memory_order_relaxed);
		}
#endif
	}

	// Packs subtree_index and priority into one word on Win64 so descent helpers fit in four
	// argument registers. See JOBLET_PACK_DESCENT_ARGS in joblet_utils.h and docs/details/descent_and_tail_calls.md.
#if JOBLET_PACK_DESCENT_ARGS
	#define JOBLET_IMPL_DESCENT_TARGET_PARAMS uint32_t packed_subtree_index_and_priority
	#define JOBLET_IMPL_DESCENT_TARGET_ARGS(subtree, subtree_index, priority) (((subtree_index) << k_descent_priority_bits) | (priority))
	#define JOBLET_IMPL_DESCENT_TARGET_FORWARD packed_subtree_index_and_priority
	#define JOBLET_IMPL_DESCENT_TARGET_UNPACK \
		const uint32_t priority = packed_subtree_index_and_priority & k_descent_priority_mask; \
		[[maybe_unused]] const uint32_t subtree_index = k_single_subtree ? 0 : (packed_subtree_index_and_priority >> k_descent_priority_bits)
	#define JOBLET_IMPL_DESCENT_TARGET_UNPACK_SUBTREE \
		JOBLET_IMPL_DESCENT_TARGET_UNPACK; \
		subtree_t& subtree = get_subtree(subtree_index)
	#define JOBLET_IMPL_DESCENT_TARGET_SUBTREE get_subtree(subtree_index)
#else
	#define JOBLET_IMPL_DESCENT_TARGET_PARAMS subtree_t& subtree, uint32_t subtree_index, uint32_t priority
	#define JOBLET_IMPL_DESCENT_TARGET_ARGS(subtree, subtree_index, priority) (subtree), (subtree_index), (priority)
	#define JOBLET_IMPL_DESCENT_TARGET_FORWARD subtree, subtree_index, priority
	#define JOBLET_IMPL_DESCENT_TARGET_UNPACK subtree_index = k_single_subtree ? 0 : subtree_index
	#define JOBLET_IMPL_DESCENT_TARGET_UNPACK_SUBTREE subtree_index = k_single_subtree ? 0 : subtree_index
	#define JOBLET_IMPL_DESCENT_TARGET_SUBTREE subtree
#endif

	// Tracks whether a thread currently drains a subtree's spill lists.
	// unclaimed must be 0 because payload memory is zero-initialized.
	enum class spill_claim_t : uint32_t
	{
		unclaimed,
		claimed,
	};

	// Pad every node to k_false_sharing_size so adjacent nodes never share a cache line.
	// Do not pack nodes tighter: cross-thread steals must not invalidate a neighbor's masks.

	// Subtree node; a tree owns up to k_max_subtrees of these, typically one per thread.
	template<uint32_t num_priorities>
	struct alignas(k_false_sharing_size) joblet_subtree_t
	{
		// Leaf nodes that may hold pending work, one mask per priority
		std::atomic<uint64_t> pending_work_mask[num_priorities];

		// Leaf nodes that may hold a free entry; shares the line with work masks because both change rarely
		std::atomic<uint64_t> free_leaf_mask;

		// Lock-free per-priority spill stacks for overflow joblets, linked through joblet_t::m_state (0 terminates).
		// Producers push with a CAS loop so a stalled thread never blocks a priority.
		// Placed on a separate cache line so spill traffic never dirties the masks above.
		alignas(k_false_sharing_size) std::atomic<uintptr_t> spill_head[num_priorities];

		// Per-priority FIFO drain lists (oldest first), linked through joblet_t::m_state.
		// The claim holder pops spill_head with one exchange, reverses the batch, and appends it here.
		// spill_drain_tail allows O(1) append and must reset to 0 when the list empties so a later
		// append never writes into a joblet that try_remove already returned.
		// Non-atomic because spill_claim (acquire CAS / release store) serializes all access.
		uintptr_t spill_drain_head[num_priorities];
		uintptr_t spill_drain_tail[num_priorities];

		// Serializes access to the drain lists above so one thread cannot read a successor pointer
		// from a joblet that another thread already returned and destroyed.
		// Threads that lose the claim skip the walk and never block.
		std::atomic<spill_claim_t> spill_claim;

		// Total spilled joblets per priority across spill_head and spill_drain_head.
		// Stored here instead of the tree so overflow writes stay on this subtree's spill line.
		// See docs/details/spill_list.md.
		std::atomic<uint32_t> num_spilled_by_priority[num_priorities];

#if defined(JOBLET_EVICTION_STATS)
		// Count of evictions in this subtree; shares the spill line because every eviction spills
		std::atomic<uint64_t> num_evictions;
#endif

#if defined(JOBLET_CASCADE_STATS)
		// Diagnostic counters for mask cascades per subtree (absent from release builds).
		// Placed on a separate cache line per subtree so updates never dirty hot mask lines.
		// Marked mutable because clear_root_work_mask takes a const subtree reference.
		alignas(k_false_sharing_size) mutable std::atomic<uint64_t> num_publish_to_subtree;
		mutable std::atomic<uint64_t> num_publish_to_root;
		mutable std::atomic<uint64_t> num_clear_to_subtree;
		mutable std::atomic<uint64_t> num_clear_to_root;
#endif
	};

#if defined(JOBLET_CASCADE_STATS)
	// Increment a diagnostic cascade counter in one line instead of preprocessor blocks on hot paths
	#define JOBLET_IMPL_COUNT_CASCADE(subtree, which) (subtree).which.fetch_add(1, std::memory_order_relaxed)
#else
	#define JOBLET_IMPL_COUNT_CASCADE(subtree, which) ((void)0)
#endif

	// Leaf node; each subtree owns k_num_leaf_nodes_per_subtree of these.
	template<uint32_t num_priorities>
	struct alignas(k_false_sharing_size) joblet_leaf_t
	{
		// Joblet entries with pending work, one mask per priority
		std::atomic<uint64_t> pending_work_mask[num_priorities];

		// Priority-agnostic free entry mask; shares the line with work masks because both change together
		std::atomic<uint64_t> free_joblet_mask;
	};

	// Domain node for multi_domain trees.
	// Mirrors the root masks of a 3-level tree with one bit per subtree in the domain. See docs/details/multi_domain_tree.md.
	template<uint32_t num_priorities>
	struct alignas(k_false_sharing_size) joblet_domain_t
	{
		struct alignas(k_false_sharing_size) work_mask_t
		{
			std::atomic<uint64_t> mask;
		};

		// Subtrees in this domain that may hold pending work, one cache line per priority
		work_mask_t pending_work_mask[num_priorities];

		// Subtrees in this domain that may hold spilled joblets, union and per priority. See docs/details/spill_list.md.
		alignas(k_false_sharing_size) std::atomic<uint64_t> spilled_subtree_mask;
		std::atomic<uint64_t> spilled_subtree_mask_by_priority[num_priorities];

		// Subtrees in this domain that may hold a free entry. See docs/details/free_mask_invariant.md.
		alignas(k_false_sharing_size) std::atomic<uint64_t> free_subtree_mask;

		// Subtrees in this domain with an idle worker (unused when k_idle_wake is false)
		alignas(k_false_sharing_size) std::atomic<uint64_t> idle_subtree_mask;
	};

	namespace joblet_impl
	{
		// Computes the expected byte size of joblet_subtree_t so the constructor can assert the layout.
		// Work masks and free_leaf_mask occupy the first cache-line granule; spill state occupies the
		// next granule(s), and optional cascade stats occupy one final granule.
		template<uint32_t num_priorities>
		constexpr size_t expected_subtree_size()
		{
			constexpr size_t granule = k_false_sharing_size;

			size_t work_mask_bytes = sizeof(uint64_t) * (num_priorities + 1);
			size_t spill_bytes = sizeof(uintptr_t) * 3 * num_priorities + sizeof(spill_claim_t) + sizeof(uint32_t) * num_priorities;
#if defined(JOBLET_EVICTION_STATS)
			spill_bytes = ((spill_bytes + sizeof(uint64_t) - 1) / sizeof(uint64_t)) * sizeof(uint64_t) + sizeof(uint64_t);
#endif
			size_t size = ((work_mask_bytes + granule - 1) / granule) * granule
				+ ((spill_bytes + granule - 1) / granule) * granule;
#if defined(JOBLET_CASCADE_STATS)
			size += granule;
#endif
			return size;
		}
	}

	// Tag and spill-word conversion helpers (no-ops when k_joblet_tags is false).
	// See docs/details/joblet_tags.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE joblet_t* joblet_tree_t<num_priorities, settings_t>::address_of(joblet_handle_t joblet)
	{
		if constexpr (settings_t::k_joblet_tags)
			return get_joblet(joblet);
		else
			return joblet;
	}

	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE joblet_t& joblet_tree_t<num_priorities, settings_t>::joblet_of(joblet_arg_t joblet)
	{
		if constexpr (settings_t::k_joblet_tags)
			return *get_joblet(joblet);
		else
			return joblet;
	}

	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE joblet_impl::joblet_handle_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::handle_of(joblet_arg_t joblet)
	{
		if constexpr (settings_t::k_joblet_tags)
			return joblet;
		else
			return &joblet;
	}

	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE joblet_impl::joblet_arg_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::arg_of(joblet_handle_t joblet)
	{
		if constexpr (settings_t::k_joblet_tags)
			return joblet;
		else
			return *joblet;
	}

	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE uint32_t joblet_tree_t<num_priorities, settings_t>::tag_of([[maybe_unused]] joblet_arg_t joblet)
	{
		if constexpr (settings_t::k_joblet_tags)
			return get_joblet_tag(joblet);
		else
			return 0;
	}

	// Encodes the spill state word for a joblet whose successor is next (0 for the end of a list)
	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE uintptr_t joblet_tree_t<num_priorities, settings_t>::spill_state(uintptr_t next, [[maybe_unused]] uint32_t tag)
	{
		if constexpr (settings_t::k_joblet_tags)
			return (next != 0 ? next : joblet_t::k_joblet_tagged_spill_end) | tag;
		else
			return next | joblet_t::k_joblet_added;
	}

	// Decodes the successor pointer from a spilled joblet's state word (0 for the end of a list)
	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE uintptr_t joblet_tree_t<num_priorities, settings_t>::spill_next(uintptr_t state)
	{
		if constexpr (settings_t::k_joblet_tags)
		{
			const uintptr_t next = state & ~uintptr_t(k_joblet_max_tag);
			return next != joblet_t::k_joblet_tagged_spill_end ? next : 0;
		}
		else
		{
			return state & joblet_t::k_joblet_spill_next_mask;
		}
	}

	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE uint32_t joblet_tree_t<num_priorities, settings_t>::spill_tag([[maybe_unused]] uintptr_t state)
	{
		if constexpr (settings_t::k_joblet_tags)
			return uint32_t(state & k_joblet_max_tag);
		else
			return 0;
	}

	// Rebuilds the handle of a joblet popped from a spill list from its address and state word
	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE joblet_impl::joblet_handle_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::spilled_handle(joblet_t* joblet, [[maybe_unused]] uintptr_t state)
	{
		if constexpr (settings_t::k_joblet_tags)
			return reinterpret_cast<joblet_ptr_t>(reinterpret_cast<uintptr_t>(joblet) | spill_tag(state));
		else
			return joblet;
	}

	// Returns true if any subtree may hold spilled joblets.
	// Uses a relaxed load as a fast hint: the spill claim and stack exchange synchronize the actual
	// drain. A stale non-zero read costs one empty scan; a stale zero read defers the drain to the
	// next retry, which matches try_remove's best-effort contract.
	// Single-subtree trees have no spilled mask and read their per-priority counts instead.
	// See docs/details/spill_list.md.
	template<uint32_t num_priorities, class settings_t>
	inline bool joblet_tree_t<num_priorities, settings_t>::has_spilled_work() const
	{
		if constexpr (k_single_subtree)
		{
			const subtree_t& subtree = get_subtree(0);

			uint32_t num_spilled_joblets = 0;

			JOBLET_FORCE_UNROLL(joblet_impl::k_max_priorities)
			for (uint32_t priority = 0; priority < k_num_priorities; ++priority)
				num_spilled_joblets |= subtree.num_spilled_by_priority[priority].load(std::memory_order_relaxed);

			return num_spilled_joblets != 0;
		}
		else
		{
			return m_spilled_subtree_mask.load(std::memory_order_relaxed) != 0;
		}
	}

	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE uint32_t joblet_tree_t<num_priorities, settings_t>::domain_of(uint32_t subtree_index) const
		requires (joblet_impl::k_is_multi_domain<settings_t>)
	{
		JOBLET_ASSERT(subtree_index < m_num_subtrees, "subtree_index out of range");

		return m_domain_tables.subtree_domain_map[subtree_index] >> k_domain_map_shift;
	}

	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE uint32_t joblet_tree_t<num_priorities, settings_t>::local_of(uint32_t subtree_index) const
		requires (joblet_impl::k_is_multi_domain<settings_t>)
	{
		JOBLET_ASSERT(subtree_index < m_num_subtrees, "subtree_index out of range");

		return m_domain_tables.subtree_domain_map[subtree_index] & k_domain_local_mask;
	}

	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE uint32_t joblet_tree_t<num_priorities, settings_t>::first_subtree_of(uint32_t domain_index) const
		requires (joblet_impl::k_is_multi_domain<settings_t>)
	{
		JOBLET_ASSERT(domain_index < m_domain_tables.num_domains, "domain_index out of range");

		return m_domain_tables.domain_first_subtree[domain_index];
	}

	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE joblet_domain_t<num_priorities>& joblet_tree_t<num_priorities, settings_t>::get_domain(uint32_t domain_index) const
		requires (joblet_impl::k_is_multi_domain<settings_t>)
	{
		JOBLET_ASSERT(domain_index < m_domain_tables.num_domains, "domain_index out of range");

		// Domain nodes sit at a power-of-2 stride so get_domain uses a shift; see calculate_domain_stride
		constexpr uint32_t stride_shift = uint32_t(std::countr_zero(calculate_domain_stride()));

		return *reinterpret_cast<domain_t*>(reinterpret_cast<uint8_t*>(m_domain_tables.domains) + (size_t(domain_index) << stride_shift));
	}

#if !defined(JOBLET_EXTERN_TEMPLATE) || defined(JOBLET_EXTERN_TEMPLATE_IMPL)
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE joblet_tree_t<num_priorities, settings_t>* joblet_tree_t<num_priorities, settings_t>::make(void* buffer, size_t buffer_size, uint32_t num_subtrees)
	{
		if (buffer == nullptr || (reinterpret_cast<uintptr_t>(buffer) % k_buffer_alignment) != 0 || buffer_size < calculate_size(num_subtrees)) [[unlikely]]
			return nullptr;

		uint8_t* payload = static_cast<uint8_t*>(buffer) + sizeof(joblet_tree_t);
		return new(buffer) joblet_tree_t(num_subtrees, payload);
	}

	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE joblet_tree_t<num_priorities, settings_t>* joblet_tree_t<num_priorities, settings_t>::make(void* buffer, size_t buffer_size, const uint32_t* domain_sizes, uint32_t num_domains)
		requires (joblet_impl::k_is_multi_domain<settings_t>)
	{
		if (buffer == nullptr || (reinterpret_cast<uintptr_t>(buffer) % k_buffer_alignment) != 0 || buffer_size < calculate_size(domain_sizes, num_domains)) [[unlikely]]
			return nullptr;

		uint8_t* payload = static_cast<uint8_t*>(buffer) + sizeof(joblet_tree_t);
		return new(buffer) joblet_tree_t(domain_sizes, num_domains, payload);
	}

	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE void joblet_tree_t<num_priorities, settings_t>::destroy(joblet_tree_t* tree)
	{
		if (tree != nullptr)
			tree->~joblet_tree_t();
	}

	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE joblet_tree_t<num_priorities, settings_t>::joblet_tree_t(uint32_t num_subtrees)
	{
		// Skip allocation for zero subtrees; a failed allocation leaves payload null and builds an invalid tree
		const size_t payload_size = calculate_payload_size(num_subtrees);
		uint8_t* payload = payload_size != 0
			? static_cast<uint8_t*>(::operator new(payload_size, std::align_val_t(k_buffer_alignment), std::nothrow))
			: nullptr;

		build(num_subtrees, payload);

		m_owns_payload = m_subtrees != nullptr;
	}

	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE joblet_tree_t<num_priorities, settings_t>::joblet_tree_t(uint32_t num_subtrees, uint8_t* payload)
	{
		build(num_subtrees, payload);
	}

	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE joblet_tree_t<num_priorities, settings_t>::joblet_tree_t(const uint32_t* domain_sizes, uint32_t num_domains)
		requires (joblet_impl::k_is_multi_domain<settings_t>)
	{
		// Skip allocation for an invalid layout so the tree stays empty with no subtrees
		const uint32_t num_subtrees = count_domain_subtrees(domain_sizes, num_domains);
		const size_t payload_size = num_subtrees != 0 ? calculate_domain_payload_size(num_domains, num_subtrees) : 0;
		uint8_t* payload = payload_size != 0
			? static_cast<uint8_t*>(::operator new(payload_size, std::align_val_t(k_buffer_alignment), std::nothrow))
			: nullptr;

		build_domains(domain_sizes, num_domains, payload);

		m_owns_payload = m_subtrees != nullptr;
	}

	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE joblet_tree_t<num_priorities, settings_t>::joblet_tree_t(const uint32_t* domain_sizes, uint32_t num_domains, uint8_t* payload)
		requires (joblet_impl::k_is_multi_domain<settings_t>)
	{
		build_domains(domain_sizes, num_domains, payload);
	}

	// Initializes a multi_domain tree payload and domain lookup tables. See docs/details/multi_domain_tree.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE void joblet_tree_t<num_priorities, settings_t>::build_domains(const uint32_t* domain_sizes, uint32_t num_domains, uint8_t* payload)
		requires (joblet_impl::k_is_multi_domain<settings_t>)
	{
		static_assert(sizeof(leaf_t) == k_false_sharing_size,
			"a leaf's work masks and its free mask have to share one line");
		// Starved removal cursors take 8 bytes per priority and can grow the context to two 128-byte lines
		static_assert(sizeof(thread_context_t) == k_false_sharing_size
			|| (settings_t::k_starved_removal_period != 0 && sizeof(thread_context_t) == 2 * k_false_sharing_size),
			"a context has to fit in one line, or a caller that allocates an array of them has two threads on a line");
		static_assert(sizeof(subtree_t) == joblet_impl::expected_subtree_size<num_priorities>(),
			"the work masks and the free leaf mask have to share the first line of a subtree, and the spill heads, the drain lists, the claim and the counts have to follow it");
		static_assert(sizeof(domain_t) == (num_priorities + 3) * k_false_sharing_size,
			"each work mask of a domain takes a line, and the spilled masks, the free mask and the idle mask take one line each");

		JOBLET_ASSERT((reinterpret_cast<uintptr_t>(payload) % k_buffer_alignment) == 0, "payload must be aligned to k_buffer_alignment");

#if defined(JOBLET_HAS_ASSERT_CHECKS)
		m_generation = joblet_impl::next_tree_generation();
#endif

		const uint32_t num_subtrees = count_domain_subtrees(domain_sizes, num_domains);

		// Leave m_num_subtrees at 0 for an invalid layout or null payload so is_valid returns false
		if (num_subtrees == 0 || payload == nullptr) [[unlikely]]
			return;

		const size_t domain_size = calculate_domain_array_size(num_domains);
		const size_t subtree_size = calculate_subtree_array_size(num_subtrees);
		const size_t leaf_node_size = calculate_leaf_node_array_size(num_subtrees);
		const size_t joblet_size = calculate_joblet_array_size(num_subtrees);

		// Zero-initialize all work masks, spilled masks, idle masks, and spill lists
		std::memset(payload, 0, calculate_domain_payload_size(num_domains, num_subtrees));

		m_domain_tables.domains = (domain_t*)payload;
		m_subtrees = (subtree_t*)(payload + domain_size);
		m_leaf_nodes = (leaf_t*)(payload + domain_size + subtree_size);
		m_joblets = (joblet_handle_t*)(payload + domain_size + subtree_size + leaf_node_size);
		m_domain_tables.subtree_domain_map = (uint16_t*)(payload + domain_size + subtree_size + leaf_node_size + joblet_size);
		m_domain_tables.domain_first_subtree = m_domain_tables.subtree_domain_map + num_subtrees;
		m_domain_tables.num_domains = num_domains;
		m_num_subtrees = num_subtrees;
		m_num_leaf_nodes = num_subtrees * joblet_tree_t::k_num_leaf_nodes_per_subtree;
		m_num_joblets = num_subtrees * joblet_tree_t::k_num_joblets_per_subtree;

		uint32_t first_subtree_index = 0;

		for (uint32_t domain_index = 0; domain_index < num_domains; ++domain_index)
		{
			const uint32_t domain_num_subtrees = domain_sizes[domain_index];

			m_domain_tables.domain_first_subtree[domain_index] = uint16_t(first_subtree_index);

			for (uint32_t local_index = 0; local_index < domain_num_subtrees; ++local_index)
				m_domain_tables.subtree_domain_map[first_subtree_index + local_index] = uint16_t((domain_index << k_domain_map_shift) | local_index);

			// Set one free bit per active subtree in this domain
			get_domain(domain_index).free_subtree_mask.store(
				domain_num_subtrees >= k_max_subtrees_per_domain ? ~0ULL : ((1ULL << domain_num_subtrees) - 1), std::memory_order_relaxed);

			first_subtree_index += domain_num_subtrees;
		}

		// Mark every entry and every leaf as free
		for (uint32_t leaf_node_index = 0; leaf_node_index < m_num_leaf_nodes; ++leaf_node_index)
			m_leaf_nodes[leaf_node_index].free_joblet_mask.store(k_all_joblets_mask, std::memory_order_relaxed);

		for (uint32_t subtree_index = 0; subtree_index < num_subtrees; ++subtree_index)
			m_subtrees[subtree_index].free_leaf_mask.store(k_all_leaves_mask, std::memory_order_relaxed);

		// Publish all initialized free masks before we mark every active domain as free
		m_free_subtree_mask.store(num_domains >= k_max_domains ? ~0ULL : ((1ULL << num_domains) - 1), std::memory_order_release);
	}

	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE void joblet_tree_t<num_priorities, settings_t>::decode_bias_lanes(uint32_t descent_bias, uint32_t& out_domain_index, uint32_t& out_local_index) const
		requires (joblet_impl::k_is_multi_domain<settings_t>)
	{
		using bias_t = joblet_impl::bias_layout_t<k_num_leaf_nodes_per_subtree, k_num_joblets_per_leaf_node, k_max_subtrees>;

		// Wrap a subtree lane that carried past the last subtree back to 0
		const uint32_t lane_subtree_index = bias_t::subtree_lane(descent_bias);
		const uint32_t subtree_index = lane_subtree_index < m_num_subtrees ? lane_subtree_index : 0;

		out_domain_index = domain_of(subtree_index);
		out_local_index = local_of(subtree_index);
	}

	// Decodes the context's bias lane through its single-entry domain-map cache.
	// Avoids a table load when repeated steals stay on the same subtree lane. See docs/details/multi_domain_tree.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE void joblet_tree_t<num_priorities, settings_t>::decode_bias_lanes(thread_context_t& context, uint32_t& out_domain_index, uint32_t& out_local_index) const
		requires (joblet_impl::k_is_multi_domain<settings_t>)
	{
		using bias_t = joblet_impl::bias_layout_t<k_num_leaf_nodes_per_subtree, k_num_joblets_per_leaf_node, k_max_subtrees>;

		const uint32_t lane_subtree_index = bias_t::subtree_lane(context.m_descent_bias);
		const uint32_t subtree_index = lane_subtree_index < m_num_subtrees ? lane_subtree_index : 0;

		// Use a branch instead of a select so a cache hit skips the table load.
		// High 16 bits hold the cached subtree index; low 16 bits hold the domain map entry.
		const uint32_t cached_lane = context.m_lane_domain_cache.value;
		uint32_t domain_map;

		if ((cached_lane >> 16) == subtree_index) [[likely]]
			domain_map = cached_lane & 0xFFFF;
		else
		{
			domain_map = m_domain_tables.subtree_domain_map[subtree_index];
			context.m_lane_domain_cache.value = (subtree_index << 16) | domain_map;
		}

		out_domain_index = domain_map >> k_domain_map_shift;
		out_local_index = domain_map & k_domain_local_mask;
	}

	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE void joblet_tree_t<num_priorities, settings_t>::build(uint32_t num_subtrees, uint8_t* payload)
	{
		// Uniform multi_domain construction groups subtrees into domains of up to 64
		if constexpr (k_multi_domain)
		{
			const uint32_t num_domains = calculate_uniform_num_domains(num_subtrees);

			uint32_t domain_sizes[k_max_domains] = {};

			for (uint32_t domain_index = 0; domain_index < num_domains; ++domain_index)
			{
				const uint32_t first_subtree_index = domain_index * k_max_subtrees_per_domain;
				const uint32_t remaining_subtrees = num_subtrees - first_subtree_index;

				domain_sizes[domain_index] = remaining_subtrees < k_max_subtrees_per_domain ? remaining_subtrees : k_max_subtrees_per_domain;
			}

			build_domains(domain_sizes, num_domains, payload);
		}
		else
		{
			// Assert cache-line layout here where the instantiated node types are complete
			static_assert(sizeof(leaf_t) == k_false_sharing_size,
				"a leaf's work masks and its free mask have to share one line");
			// Starved removal cursors take 8 bytes per priority and can grow the context to two 128-byte lines
			static_assert(sizeof(thread_context_t) == k_false_sharing_size
				|| (settings_t::k_starved_removal_period != 0 && sizeof(thread_context_t) == 2 * k_false_sharing_size),
				"a context has to fit in one line, or a caller that allocates an array of them has two threads on a line");
			static_assert(sizeof(subtree_t) == joblet_impl::expected_subtree_size<num_priorities>(),
				"the work masks and the free leaf mask have to share the first line of a subtree, and the spill heads, the drain lists, the claim and the counts have to follow it");

			// Single-subtree trees clamp any non-zero count to 1
			if constexpr (k_single_subtree)
				num_subtrees = clamp_num_subtrees(num_subtrees);

			JOBLET_ASSERT(num_subtrees <= joblet_tree_t::k_max_subtrees, "num_subtrees exceeds k_max_subtrees");
			JOBLET_ASSERT((reinterpret_cast<uintptr_t>(payload) % k_buffer_alignment) == 0, "payload must be aligned to k_buffer_alignment");

	#if defined(JOBLET_HAS_ASSERT_CHECKS)
			m_generation = joblet_impl::next_tree_generation();
	#endif

			// Leave m_num_subtrees at 0 for zero subtrees or a null payload so is_valid returns false
			if (num_subtrees == 0 || payload == nullptr) [[unlikely]]
				return;

			const size_t subtree_size = calculate_subtree_array_size(num_subtrees);
			const size_t leaf_node_size = calculate_leaf_node_array_size(num_subtrees);

			// Zero-initialize payload in case the caller reuses a buffer from a previous tree
			std::memset(payload, 0, calculate_payload_size(num_subtrees));

			// Clear the inline subtree too in case the caller reuses the tree buffer
			if constexpr (k_single_subtree)
			{
				std::memset(static_cast<void*>(&m_inline_subtree), 0, sizeof(subtree_t));
				m_subtrees = &m_inline_subtree;
			}
			else
			{
				m_subtrees = (subtree_t*)payload;
			}

			m_leaf_nodes = (leaf_t*)(payload + subtree_size);
			m_joblets = (joblet_handle_t*)(payload + subtree_size + leaf_node_size);
			m_num_subtrees = num_subtrees;
			m_num_leaf_nodes = num_subtrees * joblet_tree_t::k_num_leaf_nodes_per_subtree;
			m_num_joblets = num_subtrees * joblet_tree_t::k_num_joblets_per_subtree;

			// Initialize free masks to all active bits set (memset above set them to 0)
			for (uint32_t subtree_index = 0; subtree_index < num_subtrees; ++subtree_index)
			{
				const uint32_t leaf_node_index_start = subtree_index * joblet_tree_t::k_num_leaf_nodes_per_subtree;

				for (uint32_t leaf_node_index_within_subtree = 0; leaf_node_index_within_subtree < joblet_tree_t::k_num_leaf_nodes_per_subtree; ++leaf_node_index_within_subtree)
				{
					m_leaf_nodes[leaf_node_index_start + leaf_node_index_within_subtree].free_joblet_mask.store(k_all_joblets_mask, std::memory_order_relaxed);
				}

				// Publish leaf free masks before we set the subtree free leaf mask
				m_subtrees[subtree_index].free_leaf_mask.store(k_all_leaves_mask, std::memory_order_release);
			}

			// Set one free bit per active subtree so borrow scans stay within bounds
			if constexpr (!k_single_subtree)
				m_free_subtree_mask.store(num_subtrees >= k_max_subtrees ? ~0ULL : ((1ULL << num_subtrees) - 1), std::memory_order_release);
		}
	}

	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE joblet_tree_t<num_priorities, settings_t>::~joblet_tree_t()
	{
#if defined(JOBLET_HAS_ASSERT_CHECKS)
		JOBLET_ASSERT(m_num_unflushed_contexts.load(std::memory_order_relaxed) == 0,
			"a registered context was not flushed or destroyed before the tree");
		m_generation = 0;
#endif

		if (m_subtrees == nullptr) [[unlikely]]
			return;	// Invalid tree, nothing to check or free

		// Check leaf work masks instead of parent masks: deferred clears may leave parent bits set
		// over empty leaves, while a leaf bit is set only when a joblet occupies its entry.
#if defined(JOBLET_HAS_ASSERT_CHECKS)
		for (uint32_t leaf_node_index = 0; leaf_node_index < m_num_leaf_nodes; ++leaf_node_index)
		{
			uint64_t leaf_pending_work_mask = 0;

			for (uint32_t priority = 0; priority < k_num_priorities; ++priority)
				leaf_pending_work_mask |= m_leaf_nodes[leaf_node_index].pending_work_mask[priority].load(std::memory_order_relaxed);

			JOBLET_ASSERT(leaf_pending_work_mask == 0, "a joblet is still in the tree, remove it before the tree is destroyed");
		}
#endif

		// Verify all spill counts, stack heads, and drain lists are empty.
		// Spilled subtree masks may legally hold stale bits after a drain, so skip them here.
		for (uint32_t priority = 0; priority < k_num_priorities; ++priority)
		{
			for (uint32_t subtree_index = 0; subtree_index < m_num_subtrees; ++subtree_index)
			{
				JOBLET_ASSERT(m_subtrees[subtree_index].num_spilled_by_priority[priority].load(std::memory_order_relaxed) == 0, "spilled joblets remain at tree destruction");
				JOBLET_ASSERT(m_subtrees[subtree_index].spill_head[priority].load(std::memory_order_relaxed) == 0, "spill_head is not empty at tree destruction");
				JOBLET_ASSERT(m_subtrees[subtree_index].spill_drain_head[priority] == 0, "spill_drain_head is not empty at tree destruction");
				JOBLET_ASSERT(m_subtrees[subtree_index].spill_drain_tail[priority] == 0, "spill_drain_tail is not empty at tree destruction");
			}
		}

		// Verify every entry was returned to its free mask (catches leaked entries and unflushed contexts)
		for (uint32_t subtree_index = 0; subtree_index < m_num_subtrees; ++subtree_index)
		{
			JOBLET_ASSERT(m_subtrees[subtree_index].free_leaf_mask.load(std::memory_order_relaxed) == k_all_leaves_mask,
				"a registered context still holds free entries, flush it before the tree is destroyed");

			// Keep the index expression inside assert so release builds have no unused variable
			for (uint32_t leaf_node_index_within_subtree = 0; leaf_node_index_within_subtree < joblet_tree_t::k_num_leaf_nodes_per_subtree; ++leaf_node_index_within_subtree)
				JOBLET_ASSERT(m_leaf_nodes[(subtree_index * joblet_tree_t::k_num_leaf_nodes_per_subtree) + leaf_node_index_within_subtree].free_joblet_mask.load(std::memory_order_relaxed) == k_all_joblets_mask,
					"a registered context still holds free entries, flush it before the tree is destroyed");
		}

		// Free the base pointer of the payload allocation (differs by topology)
		if constexpr (k_single_subtree)
		{
			if (m_owns_payload)
				::operator delete(m_leaf_nodes, std::align_val_t(k_buffer_alignment));
		}
		else if constexpr (k_multi_domain)
		{
			if (m_owns_payload)
				::operator delete(m_domain_tables.domains, std::align_val_t(k_buffer_alignment));
		}
		else
		{
			if (m_owns_payload)
				::operator delete(m_subtrees, std::align_val_t(k_buffer_alignment));
		}
	}

#if defined(JOBLET_CASCADE_STATS)
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE joblet_cascade_stats_t joblet_tree_t<num_priorities, settings_t>::get_cascade_stats() const
	{
		joblet_cascade_stats_t stats;

		for (uint32_t subtree_index = 0; subtree_index < m_num_subtrees; ++subtree_index)
		{
			const subtree_t& subtree = m_subtrees[subtree_index];

			stats.num_publish_to_subtree += subtree.num_publish_to_subtree.load(std::memory_order_relaxed);
			stats.num_publish_to_root += subtree.num_publish_to_root.load(std::memory_order_relaxed);
			stats.num_clear_to_subtree += subtree.num_clear_to_subtree.load(std::memory_order_relaxed);
			stats.num_clear_to_root += subtree.num_clear_to_root.load(std::memory_order_relaxed);
		}

		return stats;
	}

	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE void joblet_tree_t<num_priorities, settings_t>::reset_cascade_stats()
	{
		for (uint32_t subtree_index = 0; subtree_index < m_num_subtrees; ++subtree_index)
		{
			subtree_t& subtree = m_subtrees[subtree_index];

			subtree.num_publish_to_subtree.store(0, std::memory_order_relaxed);
			subtree.num_publish_to_root.store(0, std::memory_order_relaxed);
			subtree.num_clear_to_subtree.store(0, std::memory_order_relaxed);
			subtree.num_clear_to_root.store(0, std::memory_order_relaxed);
		}
	}
#endif

	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE joblet_tree_stats_t<num_priorities> joblet_tree_t<num_priorities, settings_t>::get_stats() const
	{
		tree_stats_t stats;
		stats.num_subtrees = m_num_subtrees;

		for (uint32_t leaf_node_index = 0; leaf_node_index < m_num_leaf_nodes; ++leaf_node_index)
		{
			const leaf_t& leaf_node = m_leaf_nodes[leaf_node_index];

			for (uint32_t priority = 0; priority < k_num_priorities; ++priority)
			{
				const uint32_t num_leaf_joblets = std::popcount(leaf_node.pending_work_mask[priority].load(std::memory_order_relaxed));

				stats.num_total_joblets += num_leaf_joblets;
				stats.num_joblets[priority] += num_leaf_joblets;
			}

			stats.num_free_entries += std::popcount(leaf_node.free_joblet_mask.load(std::memory_order_relaxed));
		}

		// Include spilled joblets in the totals from the atomic counts.
		// Do not walk the spill lists outside spill_claim because consumers can destroy
		// popped joblets concurrently.
		for (uint32_t priority = 0; priority < k_num_priorities; ++priority)
		{
			uint32_t num_spilled_joblets = 0;

			for (uint32_t subtree_index = 0; subtree_index < m_num_subtrees; ++subtree_index)
				num_spilled_joblets += m_subtrees[subtree_index].num_spilled_by_priority[priority].load(std::memory_order_relaxed);

			stats.num_spilled_joblets += num_spilled_joblets;
			stats.num_total_joblets += num_spilled_joblets;
			stats.num_joblets[priority] += num_spilled_joblets;
		}

#if defined(JOBLET_EVICTION_STATS)
		for (uint32_t subtree_index = 0; subtree_index < m_num_subtrees; ++subtree_index)
			stats.num_evictions += m_subtrees[subtree_index].num_evictions.load(std::memory_order_relaxed);
#endif

		return stats;
	}
#endif
}
