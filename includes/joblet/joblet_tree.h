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

#include "joblet/joblet.h"
#include "joblet/joblet_boost_context.h"
#include "joblet/joblet_priority.h"
#include "joblet/joblet_thread_context.h"
#include "joblet/joblet_tree_settings.h"
#include "joblet/joblet_tree_stats.h"
#include "joblet/joblet_utils.h"
#include "joblet/joblet_version.h"

#include <atomic>
#include <bit>
#include <cstdint>
#include <type_traits>

// Opt-in extern template mode: define JOBLET_EXTERN_TEMPLATE in consumer translation units
// to skip cold tree paths while hot entry points stay header-visible.
// Define JOBLET_EXTERN_TEMPLATE_IMPL in the translation unit that explicitly instantiates the tree.
//
// Cold member functions omit inline in extern template mode so extern template class
// suppresses implicit instantiation.
#if defined(JOBLET_EXTERN_TEMPLATE)
	#define JOBLET_IMPL_INLINE
#else
	#define JOBLET_IMPL_INLINE inline
#endif

// Inlining try_reserve_joblet_at_priority into evict_or_spill_joblet increases Retire Queue
// stalls on x64 (Zen+) and regresses contended eviction by 4% to 7%. Keep it out of line on
// x64, and force-inline it elsewhere (arm64 M1 showed no regression).
#if defined(_M_X64) || defined(__x86_64__)
	#define JOBLET_IMPL_RESERVE_JOBLET_INLINE JOBLET_IMPL_INLINE
#else
	#define JOBLET_IMPL_RESERVE_JOBLET_INLINE JOBLET_FORCE_INLINE
#endif

namespace joblet
{
	/// Bitmask returned by both add overloads when k_idle_wake is true.
	/// Each set bit marks a subtree (or domain in multi_domain) with no awake worker.
	///
	/// Uses an unscoped enum over uint64_t instead of a class so it returns in a register on
	/// every ABI. On Microsoft x64, a class return value passes through memory, which adds a
	/// stack frame to add and breaks tail calls (see joblet_ptr_t in joblet.h). An enum stays
	/// a scalar integer, attaches [[nodiscard]] only when k_idle_wake is true, and converts
	/// implicitly to uint64_t.
	enum [[nodiscard("wake an idle worker when the mask is not 0")]] joblet_idle_mask_t : uint64_t
	{
	};

	namespace joblet_impl
	{
		// Entry and return handle type: joblet_t* by default, or joblet_ptr_t with k_joblet_tags.
		// Declared outside joblet_tree_t so out-of-line impl definitions can name it in return types.
		template<class settings_t>
		using joblet_handle_for_t = std::conditional_t<settings_t::k_joblet_tags, joblet_ptr_t, joblet_t*>;

		// Parameter type for single add: joblet_t& by default, or joblet_ptr_t with k_joblet_tags.
		template<class settings_t>
		using joblet_arg_for_t = std::conditional_t<settings_t::k_joblet_tags, joblet_ptr_t, joblet_t&>;

		// Return type for both add overloads: void by default, or joblet_idle_mask_t with k_idle_wake.
		template<class settings_t>
		using add_result_for_t = std::conditional_t<settings_t::k_idle_wake, joblet_idle_mask_t, void>;
	}

	template<uint32_t num_priorities>
	struct joblet_subtree_t;
	template<uint32_t num_priorities>
	struct joblet_leaf_t;
	template<uint32_t num_priorities>
	struct joblet_domain_t;

	/// Concurrent, strict-priority work tree.
	/// Callers add joblets with a priority in [0, num_priorities), where 0 is the highest
	/// priority, and workers remove joblets highest priority first.
	///
	/// Both num_priorities and settings_t are part of the type, so contexts match their tree
	/// at compile time and one program can hold trees with different settings.
	/// See joblet_priority_t for optional names on a 4-priority tree, and joblet_tree_settings_t
	/// for compile-time options.
	///
	/// Each registered thread owns a home subtree that it adds to and drains first, then steals
	/// from other subtrees when its own subtree is empty. Construct a tree directly or place it
	/// in caller-owned memory with make(), then bind one joblet_thread_context_t per worker.
	/// add() never fails for lack of room; try_remove() is best effort.
	///
	/// Priority order is strict by default, so continuous high-priority work can starve lower
	/// priorities. Use boost_n() from a heartbeat thread or set k_starved_removal_period to
	/// bound that wait.
	///
	/// Non-copyable and non-movable because bound contexts hold this tree's address.
	/// Aligned to k_false_sharing_size. Flush or destroy every context before you destroy the tree.
	template<uint32_t num_priorities, class settings_t>
	class alignas(k_false_sharing_size) joblet_tree_t
	{
	public:
		/// Compile-time settings type for this tree.
		using settings_type = settings_t;

		/// Number of priority levels in this tree. Valid priorities are in [0, k_num_priorities).
		static constexpr uint32_t k_num_priorities = num_priorities;

		/// Maximum priority count supported by any tree (see joblet_impl::k_max_priorities).
		static constexpr uint32_t k_max_priorities = joblet_impl::k_max_priorities;

		/// Priority mask with one bit set for every priority in this tree (bit N is priority N).
		static constexpr uint32_t k_all_priorities_mask = (1U << num_priorities) - 1;

		/// Steal mask with every bit set (bit N is subtree N, or domain N in multi_domain).
		static constexpr uint64_t k_all_subtrees_mask = ~0ULL;

		/// Alias of k_all_subtrees_mask for multi_domain callers.
		static constexpr uint64_t k_all_domains_mask = ~0ULL;

		static_assert(k_num_priorities >= 1, "a tree needs at least one priority");
		static_assert(k_num_priorities <= k_max_priorities,
			"the work masks of a leaf and its free mask have to share one line, see joblet_impl::k_max_priorities");
		static_assert(joblet_impl::tree_settings<settings_t>, "settings_t is not valid, see joblet_impl::tree_settings");
		static_assert(settings_t::k_starved_removal_period == 0 || k_num_priorities > joblet_impl::k_first_boosted_priority,
			"a tree of one or two priorities has no priority to serve below priority 1, see k_starved_removal_period");

		/// Thread context type matched to this tree's template arguments.
		using thread_context_t = joblet_thread_context_t<num_priorities, settings_t>;

		/// Boost context type matched to this tree's template arguments.
		using boost_context_t = joblet_boost_context_t<num_priorities, settings_t>;

		/// Tree stats type matched to this tree's priority count.
		using tree_stats_t = joblet_tree_stats_t<num_priorities>;

		/// Joblet parameter type for single add(); switches to joblet_ptr_t when k_joblet_tags is true.
		using joblet_arg_t = joblet_impl::joblet_arg_for_t<settings_t>;

		/// Joblet handle type for batch add() and try_remove(); switches to joblet_ptr_t when k_joblet_tags is true.
		using joblet_handle_t = joblet_impl::joblet_handle_for_t<settings_t>;

		/// Return type of add(): void by default, or joblet_idle_mask_t when k_idle_wake is true.
		using add_result_t = joblet_impl::add_result_for_t<settings_t>;

		/// Sentinel returned by claim_idle_worker() when another thread claims every idle bit first.
		static constexpr uint32_t k_no_idle_worker = ~0U;

		/// True when every exit of add() (single and batch, including pure spill) ends on a full
		/// memory barrier after the publish.
		///
		/// Event-count callers need their own seq_cst fence after add() when this constant is false
		/// (including on x86, where the pure-spill exit ends on a release store). When true, callers
		/// can omit that fence. See docs/details/miss_and_parking_guarantee.md.
		static constexpr bool k_add_ends_on_full_barrier = settings_t::k_idle_wake;

		static_assert(!settings_t::k_joblet_tags || alignof(joblet_t) > k_joblet_max_tag,
			"a tag rides in the low bits of a joblet's address, so a joblet has to leave three of them clear");

		/// Leaf count per subtree from settings_t (a power of 2 in [1, 64]).
		static constexpr uint32_t k_num_leaf_nodes_per_subtree = settings_t::k_num_leaf_nodes_per_subtree;

		/// Joblet slot count per leaf from settings_t (a power of 2 in [1, 64]).
		static constexpr uint32_t k_num_joblets_per_leaf_node = settings_t::k_num_joblets_per_leaf_node;

		/// Resident joblet capacity per subtree before it borrows, evicts, or spills onto intrusive lists.
		static constexpr uint32_t k_num_joblets_per_subtree = k_num_leaf_nodes_per_subtree * k_num_joblets_per_leaf_node;

		/// Maximum subtree count for this topology (1 for single_subtree, 64 for single_domain, 4096 for multi_domain).
		/// Extra worker threads share subtrees via aliasing.
		static constexpr uint32_t k_max_subtrees = joblet_impl::k_is_single_subtree<settings_t> ? 1
			: (joblet_impl::k_is_multi_domain<settings_t> ? 4096 : 64);

		/// Maximum domain count for this topology (64 for multi_domain, 1 otherwise).
		static constexpr uint32_t k_max_domains = joblet_impl::k_is_multi_domain<settings_t> ? 64 : 1;

		/// Maximum subtrees per domain (one 64-bit mask per level).
		static constexpr uint32_t k_max_subtrees_per_domain = 64;

		/// Number of free entries a context reserves per cache refill.
		/// Takes a small run rather than a whole leaf so refill does not immediately mark the leaf full.
		/// Removals into the anchored leaf can grow the cache up to k_num_joblets_per_leaf_node.
		static constexpr uint32_t k_num_cached_free_entries = 8;

		/// Required alignment for buffers passed to make().
		static constexpr size_t k_buffer_alignment = k_false_sharing_size;

		/// Returns the total byte size that make() needs for a tree with num_subtrees subtrees.
		/// constexpr so callers can size static buffers. Defined in-class so MSVC does not emit
		/// C4506 when an extern template consumer calls it at run time.
		static constexpr size_t calculate_size(uint32_t num_subtrees)
		{
			// Class alignment guarantees the payload starts on a cache-line boundary.
			static_assert(sizeof(joblet_tree_t) % k_buffer_alignment == 0, "the payload has to start on a line boundary");

			return sizeof(joblet_tree_t) + calculate_payload_size(num_subtrees);
		}

		/// Returns the total byte size that make() needs for a multi_domain tree with domain_sizes.
		/// An invalid domain layout returns sizeof(joblet_tree_t) alone.
		static constexpr size_t calculate_size(const uint32_t* domain_sizes, uint32_t num_domains)
			requires (joblet_impl::k_is_multi_domain<settings_t>)
		{
			static_assert(sizeof(joblet_tree_t) % k_buffer_alignment == 0, "the payload has to start on a line boundary");

			const uint32_t num_subtrees = count_domain_subtrees(domain_sizes, num_domains);

			return sizeof(joblet_tree_t) + (num_subtrees != 0 ? calculate_domain_payload_size(num_domains, num_subtrees) : 0);
		}

		/// Constructs a tree and its payload in a caller-owned buffer without heap allocation.
		/// Returns nullptr and leaves buffer unchanged if alignment < k_buffer_alignment or
		/// buffer_size < calculate_size(num_subtrees). num_subtrees == 0 creates an invalid tree.
		/// Call destroy() (not delete) before you free buffer.
		static joblet_tree_t* make(void* buffer, size_t buffer_size, uint32_t num_subtrees);

		/// Constructs a multi_domain tree with explicit domain_sizes in a caller-owned buffer.
		/// Uses the same alignment, size (calculate_size(domain_sizes, num_domains)), and destroy() rules.
		static joblet_tree_t* make(void* buffer, size_t buffer_size, const uint32_t* domain_sizes, uint32_t num_domains)
			requires (joblet_impl::k_is_multi_domain<settings_t>);

		/// Destroys a tree created by make() and does not free its buffer. Does nothing for nullptr.
		static void destroy(joblet_tree_t* tree);

		/// Constructs a tree and allocates its payload in one aligned global operator new call.
		/// On allocation failure, num_subtrees == 0, or num_subtrees > k_max_subtrees, the tree
		/// has no subtrees and is_valid() returns false (no exception is thrown).
		/// In multi_domain, subtrees group into domains of 64 with any remainder in the last domain.
		explicit joblet_tree_t(uint32_t num_subtrees);

		/// Constructs a multi_domain tree with num_domains domains of domain_sizes[N] subtrees each.
		/// Subtrees in each domain occupy consecutive flat indices so callers can map domains to
		/// CCXs, NUMA nodes, or core clusters. num_domains must be in [1, k_max_domains] and each
		/// size in [1, k_max_subtrees_per_domain], otherwise is_valid() returns false.
		joblet_tree_t(const uint32_t* domain_sizes, uint32_t num_domains)
			requires (joblet_impl::k_is_multi_domain<settings_t>);

		joblet_tree_t(const joblet_tree_t&) = delete;
		joblet_tree_t& operator=(const joblet_tree_t&) = delete;

		/// Frees the payload allocated by the constructor; frees nothing for a tree built by make().
		~joblet_tree_t();

		/// Returns true if the tree holds at least one subtree and can accept contexts and work.
		bool is_valid() const { return m_num_subtrees != 0; }

		/// Returns the number of domains in a multi_domain tree, or 0 if the tree is invalid.
		uint32_t get_num_domains() const
			requires (joblet_impl::k_is_multi_domain<settings_t>)
		{
			return m_domain_tables.num_domains;
		}

		/// Returns the number of subtrees in domain_index.
		uint32_t get_domain_size(uint32_t domain_index) const
			requires (joblet_impl::k_is_multi_domain<settings_t>)
		{
			JOBLET_ASSERT(domain_index < m_domain_tables.num_domains, "domain_index out of range");

			const uint32_t end_subtree_index = domain_index + 1 < m_domain_tables.num_domains
				? m_domain_tables.domain_first_subtree[domain_index + 1] : m_num_subtrees;

			return end_subtree_index - m_domain_tables.domain_first_subtree[domain_index];
		}

		/// Converts a (domain_index, local_index) pair into a flat subtree index.
		uint32_t subtree_index_of(uint32_t domain_index, uint32_t local_index) const
			requires (joblet_impl::k_is_multi_domain<settings_t>)
		{
			JOBLET_ASSERT(domain_index < m_domain_tables.num_domains, "domain_index out of range");
			JOBLET_ASSERT(local_index < get_domain_size(domain_index), "local_index out of range");

			return m_domain_tables.domain_first_subtree[domain_index] + local_index;
		}

		/// Returns the domain index that owns subtree_index.
		uint32_t domain_index_of(uint32_t subtree_index) const
			requires (joblet_impl::k_is_multi_domain<settings_t>)
		{
			JOBLET_ASSERT(subtree_index < m_num_subtrees, "subtree_index out of range");

			return domain_of(subtree_index);
		}

		// Entry points (add, try_remove, boost_n) carry no noinline attribute so the caller's
		// compiler chooses whether to inline them. See docs/details/entry_point_inlining.md.

		/// Adds one joblet at priority (must be < k_num_priorities; 0 is highest; asserted only).
		/// Never fails for lack of room: when all entries are full, the tree parks extra joblets
		/// on intrusive spill lists and seats them as entries free up. Spilled joblets at equal
		/// priority have no FIFO guarantee, but removals drain them until the lists are empty.
		///
		/// An unbound or foreign context traps when k_validate_context is true, and asserts when
		/// assert checks are enabled (undefined behavior otherwise) when false.
		/// With k_idle_wake, every exit of add() ends on a full barrier after the publish
		/// (k_add_ends_on_full_barrier is true) and returns the idle mask read after publish; pass
		/// non-zero masks to claim_idle_worker().
		add_result_t add(thread_context_t& context, joblet_arg_t joblet, uint32_t priority);

		/// Marks context's subtree (or its domain in multi_domain) as idle with a full barrier.
		/// Call announce_idle(), try one final try_remove() (or try_remove_final() for masked
		/// workers), and sleep only if that removal misses and a read-only check (contains() or
		/// contains_below()) finds no work. See docs/details/miss_and_parking_guarantee.md.
		void announce_idle(const thread_context_t& context)
			requires (settings_t::k_idle_wake);

		/// Clears context's subtree idle bit when a worker takes work after announce_idle() or wakes.
		/// Returns false if an add already claimed the bit, which means a wake is in flight.
		/// In multi_domain, clears only the domain's subtree bit; the next claim cleans empty domains.
		bool cancel_idle(const thread_context_t& context)
			requires (settings_t::k_idle_wake);

		/// Atomically claims one idle subtree from idle_mask and returns its flat subtree index,
		/// or k_no_idle_worker if no eligible bit remains. Wake one sleeper on that subtree.
		/// preferred_mask biases selection toward nearby subtrees (or domains in multi_domain)
		/// before other eligible idle subtrees.
		/// eligible_mask restricts claims to subtrees (or domains in multi_domain) whose bits are
		/// set, so an add for one worker class never wakes a worker of another class.
		uint32_t claim_idle_worker(joblet_idle_mask_t idle_mask,
			uint64_t preferred_mask = k_all_subtrees_mask,
			uint64_t eligible_mask = k_all_subtrees_mask)
			requires (settings_t::k_idle_wake);

		/// Issues a full fence and returns the idle mask for paths that publish work without add()
		/// (for example, a heartbeat thread after boost_n() raises work).
		joblet_idle_mask_t get_idle_mask() const
			requires (settings_t::k_idle_wake);

		/// Adds a batch of count joblets at priority with lower per-joblet overhead than single add().
		/// Shares the same priority, spill, context validation, and k_idle_wake rules as single add()
		/// (including the full barrier on every exit when k_idle_wake is true).
		/// Returns 0 with k_idle_wake when count is 0.
		add_result_t add(thread_context_t& context, const joblet_handle_t* joblets, uint32_t count, uint32_t priority);

		/// Attempts to remove one joblet at the highest available priority.
		/// Best effort: nullptr means this attempt missed, not that the tree is empty.
		/// A concurrent race or single-subtree scan can miss while work exists, so workers should
		/// retry before they park. A call that overlaps no other call never misses published work,
		/// which makes the announce-fence-retry-sleep wake protocol safe.
		///
		/// Advances context's descent bias past the removed entry. Strict priority order by default;
		/// with k_starved_removal_period, one call per period may take a lower priority (never while
		/// priority 0 holds work). Uses the same context validation rules as add().
		joblet_handle_t try_remove(thread_context_t& context);

		/// Attempts to remove one joblet filtered by priority_mask (bit N is priority N) and
		/// steal_mask (bit N is subtree N, or domain N in multi_domain).
		///
		/// Strict priority order applies among bits set in priority_mask; priorities outside the mask
		/// are ignored, and a mask of 0 returns nullptr. Every priority that callers add must appear
		/// in at least one worker's mask.
		///
		/// Always checks context's own subtree regardless of steal_mask, then steals from subtrees
		/// (or domains) set in steal_mask. Never sacrifices priority order to satisfy steal_mask:
		/// if an unmasked subtree holds higher-priority work in priority_mask, the call returns
		/// nullptr rather than take lower-priority work. A steal_mask of 0 drains only the home subtree.
		///
		/// Counts toward k_starved_removal_period within priority_mask (priority 0 blocks only when
		/// present in priority_mask). May return nullptr once on a stale home-subtree bit before a
		/// retry moves on.
		///
		/// Note: one context shares one descent bias across all priorities. If one priority is
		/// sampled occasionally among other priorities, bind a dedicated context to that subtree so
		/// its bias advances evenly. See docs/details/masked_removal.md.
		joblet_handle_t try_remove(thread_context_t& context, uint32_t priority_mask, uint64_t steal_mask = k_all_subtrees_mask);

		/// Performs the final masked removal check before a worker parks.
		///
		/// Calls masked try_remove() up to popcount(priority_mask & k_all_priorities_mask) + 1 times
		/// so any stale local subtree bits clear and the final attempt reaches the root scan and spill
		/// lists. Use this after announce_idle() or an event-count fence for workers that must not
		/// take priorities outside priority_mask. See docs/details/miss_and_parking_guarantee.md.
		joblet_handle_t try_remove_final(thread_context_t& context, uint32_t priority_mask, uint64_t steal_mask = k_all_subtrees_mask);

		/// Returns true if the tree currently holds work at any priority in priority_mask
		/// (bit N is priority N; defaults to k_all_priorities_mask).
		///
		/// Best effort and read-only: checks each selected priority's root mask and spill mask
		/// (or subtree masks in single_subtree). May return true for a stale set bit left by a
		/// deferred clear; a caller that loops on it calls try_remove(), which clears the stale bit.
		bool contains(uint32_t priority_mask = k_all_priorities_mask) const;

		/// Returns true when the tree holds no work, and false otherwise.
		///
		/// Best effort and read-only: checks every priority's root mask and spill mask (or subtree
		/// masks in single_subtree) with unrolled fixed-bound loops. True may be a false positive
		/// under concurrent activity, because another thread can hold a joblet in flight (bulk
		/// steal, eviction, spill drain, or boost) or open a mask clear window. False may also
		/// occur on a stale set bit left by a deferred clear.
		bool empty() const;

		/// Returns true if the tree currently holds work with a higher priority (lower index) than
		/// priority. Always false for priority 0. Pass k_num_priorities to test any priority.
		///
		/// Best effort and read-only: costs one load of each higher priority's root mask and spill
		/// count. May return true for a stale set bit left by a deferred clear; a caller that loops
		/// on it calls try_remove(), which clears the stale bit. Long joblets can poll this with
		/// their own priority to decide whether to yield.
		bool contains_below(uint32_t priority) const;

		/// Raises lower-priority joblets by one priority (up to num_joblets per priority) to bound
		/// starvation under continuous high-priority load. Typically called by a heartbeat thread.
		///
		/// Raises a priority only when contains_below() is true for it, and never raises into
		/// priority 0 (so priority 1 is never raised, and trees with 1 or 2 priorities have no boost_n).
		/// Processes higher priorities first so one call raises any joblet by at most one level.
		/// Resident entries keep their slot; spilled joblets move to the tail of their new priority.
		///
		/// Returns the total number of joblets raised, or 0 if context is not bound to this tree.
		/// Advances context's cursors so subsequent calls spread across the tree. With k_idle_wake,
		/// call get_idle_mask() after boost_n() returns non-zero to wake an idle worker.
		uint32_t boost_n(boost_context_t& context, uint32_t num_joblets)
			requires (num_priorities > joblet_impl::k_first_boosted_priority);

		/// Returns a snapshot of work and free-entry counts.
		/// Flush every active thread context first so cached free entries return to the free masks.
		tree_stats_t get_stats() const;

#if defined(JOBLET_CASCADE_STATS)
		/// Returns diagnostic counters for work-mask cascades across all subtrees (see joblet_cascade_stats_t).
		/// Counters use relaxed atomics, so read them between quiet windows.
		joblet_cascade_stats_t get_cascade_stats() const;

		/// Resets all diagnostic cascade counters to zero between quiet windows.
		void reset_cascade_stats();
#endif

	private:
		using subtree_t = joblet_subtree_t<num_priorities>;
		using leaf_t = joblet_leaf_t<num_priorities>;
		using domain_t = joblet_domain_t<num_priorities>;

		// Bitmasks with one bit per leaf in a subtree and one bit per slot in a leaf.
		static constexpr uint64_t k_all_leaves_mask = ~0ULL >> (64 - k_num_leaf_nodes_per_subtree);
		static constexpr uint64_t k_all_joblets_mask = ~0ULL >> (64 - k_num_joblets_per_leaf_node);

		// Topology flags from settings_t (see k_topology in joblet_tree_settings_t).
		static constexpr bool k_single_subtree = joblet_impl::k_is_single_subtree<settings_t>;
		static constexpr bool k_multi_domain = joblet_impl::k_is_multi_domain<settings_t>;

		// Bit layout of a subtree_domain_map entry: domain index in high bits, local index in low 6 bits.
		static constexpr uint32_t k_domain_map_shift = 6;
		static constexpr uint32_t k_domain_local_mask = (1U << k_domain_map_shift) - 1;

		static_assert(k_max_subtrees_per_domain == (1U << k_domain_map_shift), "a domain map entry has to hold a whole domain");

		// Sentinel passed to multi_domain spill helpers to select the combined any-priority mask.
		static constexpr uint32_t k_any_spill_priority = k_num_priorities;

		// Returns total subtrees across domain_sizes, or 0 if the domain layout is invalid.
		static constexpr uint32_t count_domain_subtrees(const uint32_t* domain_sizes, uint32_t num_domains)
			requires (joblet_impl::k_is_multi_domain<settings_t>)
		{
			if (domain_sizes == nullptr || num_domains == 0 || num_domains > k_max_domains)
				return 0;

			uint32_t num_subtrees = 0;

			for (uint32_t domain_index = 0; domain_index < num_domains; ++domain_index)
			{
				if (domain_sizes[domain_index] == 0 || domain_sizes[domain_index] > k_max_subtrees_per_domain)
					return 0;

				num_subtrees += domain_sizes[domain_index];
			}

			return num_subtrees;
		}

		// Returns how many 64-subtree domains hold num_subtrees, or 0 if num_subtrees is out of range.
		static constexpr uint32_t calculate_uniform_num_domains(uint32_t num_subtrees)
			requires (joblet_impl::k_is_multi_domain<settings_t>)
		{
			if (num_subtrees == 0 || num_subtrees > k_max_subtrees)
				return 0;

			return (num_subtrees + k_max_subtrees_per_domain - 1) / k_max_subtrees_per_domain;
		}

		// Payload sizes for multi_domain nodes and lookup tables.
		static constexpr size_t calculate_domain_array_size(uint32_t num_domains)
			requires (joblet_impl::k_is_multi_domain<settings_t>)
		{
			return align_to(size_t(num_domains) * calculate_domain_stride(), k_false_sharing_size);
		}

		// Power-of-2 stride between domain_t elements so get_domain() compiles to a shift.
		static constexpr size_t calculate_domain_stride()
			requires (joblet_impl::k_is_multi_domain<settings_t>)
		{
			return std::bit_ceil(sizeof(domain_t));
		}

		static constexpr size_t calculate_domain_table_size(uint32_t num_domains, uint32_t num_subtrees)
			requires (joblet_impl::k_is_multi_domain<settings_t>)
		{
			return align_to(size_t(num_subtrees + num_domains) * sizeof(uint16_t), k_false_sharing_size);
		}

		static constexpr size_t calculate_domain_payload_size(uint32_t num_domains, uint32_t num_subtrees)
			requires (joblet_impl::k_is_multi_domain<settings_t>)
		{
			return calculate_domain_array_size(num_domains) + calculate_subtree_array_size(num_subtrees)
				+ calculate_leaf_node_array_size(num_subtrees) + calculate_joblet_array_size(num_subtrees)
				+ calculate_domain_table_size(num_domains, num_subtrees);
		}

		// Clamps non-zero subtree counts to 1 for single_subtree trees and keeps 0 (invalid).
		static constexpr uint32_t clamp_num_subtrees(uint32_t num_subtrees)
		{
			if constexpr (k_single_subtree)
				return num_subtrees != 0 ? 1 : 0;
			else
				return num_subtrees;
		}

		// Payload array sizes, each padded to k_false_sharing_size.
		// single_subtree embeds its subtree in the tree object, so its subtree array size is 0.
		static constexpr size_t calculate_subtree_array_size(uint32_t num_subtrees)
		{
			if constexpr (k_single_subtree)
			{
				(void)num_subtrees;
				return 0;
			}
			else
			{
				return align_to(size_t(num_subtrees) * sizeof(subtree_t), k_false_sharing_size);
			}
		}

		static constexpr size_t calculate_leaf_node_array_size(uint32_t num_subtrees)
		{
			return align_to(size_t(num_subtrees) * joblet_tree_t::k_num_leaf_nodes_per_subtree * sizeof(leaf_t), k_false_sharing_size);
		}

		static constexpr size_t calculate_joblet_array_size(uint32_t num_subtrees)
		{
			return align_to(size_t(num_subtrees) * joblet_tree_t::k_num_joblets_per_subtree * sizeof(joblet_handle_t), k_false_sharing_size);
		}

		static constexpr size_t calculate_payload_size(uint32_t num_subtrees)
		{
			if constexpr (k_multi_domain)
			{
				const uint32_t num_domains = calculate_uniform_num_domains(num_subtrees);

				return num_domains != 0 ? calculate_domain_payload_size(num_domains, num_subtrees) : 0;
			}
			else
			{
				if constexpr (k_single_subtree)
					num_subtrees = clamp_num_subtrees(num_subtrees);

				return calculate_subtree_array_size(num_subtrees) + calculate_leaf_node_array_size(num_subtrees) + calculate_joblet_array_size(num_subtrees);
			}
		}

		// Returns the subtree at subtree_index (fixed offset to m_inline_subtree in single_subtree).
		JOBLET_FORCE_INLINE subtree_t& get_subtree([[maybe_unused]] uint32_t subtree_index)
		{
			if constexpr (k_single_subtree)
			{
				JOBLET_ASSERT(subtree_index == 0, "single_subtree tree has only subtree 0");
				return m_inline_subtree;
			}
			else
			{
				return m_subtrees[subtree_index];
			}
		}

		JOBLET_FORCE_INLINE const subtree_t& get_subtree([[maybe_unused]] uint32_t subtree_index) const
		{
			if constexpr (k_single_subtree)
			{
				JOBLET_ASSERT(subtree_index == 0, "single_subtree tree has only subtree 0");
				return m_inline_subtree;
			}
			else
			{
				return m_subtrees[subtree_index];
			}
		}

		// Returns context's home subtree index (compile-time 0 in single_subtree to skip a load).
		static JOBLET_FORCE_INLINE uint32_t subtree_index_of(const thread_context_t& context)
		{
			if constexpr (k_single_subtree)
			{
				JOBLET_ASSERT(context.m_subtree_index == 0, "single_subtree tree has only subtree 0");
				return 0;
			}
			else
			{
				return context.m_subtree_index;
			}
		}

		// Constructors over caller-owned payload memory used by make(); a null payload creates an invalid tree.
		joblet_tree_t(uint32_t num_subtrees, uint8_t* payload);
		joblet_tree_t(const uint32_t* domain_sizes, uint32_t num_domains, uint8_t* payload)
			requires (joblet_impl::k_is_multi_domain<settings_t>);

		// Initializes payload arrays and free masks for all constructors.
		JOBLET_IMPL_INLINE void build(uint32_t num_subtrees, uint8_t* payload);
		JOBLET_IMPL_INLINE void build_domains(const uint32_t* domain_sizes, uint32_t num_domains, uint8_t* payload)
			requires (joblet_impl::k_is_multi_domain<settings_t>);

		// multi_domain lookup helpers (off the local-subtree hot path; see docs/details/multi_domain_tree.md).
		JOBLET_FORCE_INLINE uint32_t domain_of(uint32_t subtree_index) const
			requires (joblet_impl::k_is_multi_domain<settings_t>);
		JOBLET_FORCE_INLINE uint32_t local_of(uint32_t subtree_index) const
			requires (joblet_impl::k_is_multi_domain<settings_t>);
		JOBLET_FORCE_INLINE uint32_t first_subtree_of(uint32_t domain_index) const
			requires (joblet_impl::k_is_multi_domain<settings_t>);
		JOBLET_FORCE_INLINE domain_t& get_domain(uint32_t domain_index) const
			requires (joblet_impl::k_is_multi_domain<settings_t>);

		// Decodes a descent bias (or context bias via m_lane_domain_cache) into domain and local indices.
		JOBLET_FORCE_INLINE void decode_bias_lanes(uint32_t descent_bias, uint32_t& out_domain_index, uint32_t& out_local_index) const
			requires (joblet_impl::k_is_multi_domain<settings_t>);
		JOBLET_FORCE_INLINE void decode_bias_lanes(thread_context_t& context, uint32_t& out_domain_index, uint32_t& out_local_index) const
			requires (joblet_impl::k_is_multi_domain<settings_t>);

		// multi_domain work-mask publish, restore, and clear helpers (see docs/details/multi_domain_tree.md).
		JOBLET_FORCE_INLINE void publish_domain_work_bit(uint32_t priority, uint32_t subtree_index)
			requires (joblet_impl::k_is_multi_domain<settings_t>);
		JOBLET_FORCE_INLINE void restore_domain_work_bit(uint32_t priority, uint32_t subtree_index)
			requires (joblet_impl::k_is_multi_domain<settings_t>);
		JOBLET_IMPL_INLINE void clear_domain_work_bit(uint32_t priority, uint32_t subtree_index, const subtree_t& subtree)
			requires (joblet_impl::k_is_multi_domain<settings_t>);
		JOBLET_IMPL_INLINE void clear_top_work_mask(uint32_t priority, uint32_t domain_index)
			requires (joblet_impl::k_is_multi_domain<settings_t>);

		// multi_domain root-scan helpers (see docs/details/multi_domain_tree.md).
		// try_remove_from_domains is force-inlined so the constant bool stays out of a 5th stack arg on Win64.
		// try_remove_from_domains_slow stays out of line so the fast first-subtree path pays no frame.
		JOBLET_FORCE_INLINE joblet_handle_t try_remove_from_domains_at_priority(thread_context_t& context, uint32_t priority, uint64_t top_mask, uint32_t lane_domain_index, uint32_t lane_local_index, uint32_t excluded_subtree_index)
			requires (joblet_impl::k_is_multi_domain<settings_t>);
		JOBLET_FORCE_INLINE joblet_handle_t try_remove_from_domain_at_priority(thread_context_t& context, uint32_t priority, uint32_t domain_index, uint64_t domain_pending_work_mask, uint64_t local_lane_mask, uint32_t excluded_subtree_index)
			requires (joblet_impl::k_is_multi_domain<settings_t>);
		JOBLET_FORCE_INLINE joblet_handle_t try_remove_from_domains(thread_context_t& context, uint32_t start_priority, uint64_t start_top_mask, bool is_own_subtree_excluded)
			requires (joblet_impl::k_is_multi_domain<settings_t>);
		joblet_handle_t try_remove_from_domains_slow(thread_context_t& context, uint32_t start_priority, uint64_t start_top_mask)
			requires (joblet_impl::k_is_multi_domain<settings_t>);
		JOBLET_FORCE_INLINE uint64_t load_other_domains_mask(uint32_t priority, uint32_t subtree_index, const subtree_t& subtree)
			requires (joblet_impl::k_is_multi_domain<settings_t>);

		// multi_domain free-mask helpers (see docs/details/multi_domain_tree.md).
		JOBLET_IMPL_INLINE void publish_domain_free_bit(uint32_t subtree_index)
			requires (joblet_impl::k_is_multi_domain<settings_t>);
		JOBLET_IMPL_INLINE void clear_free_top_mask(uint32_t domain_index)
			requires (joblet_impl::k_is_multi_domain<settings_t>);
		JOBLET_IMPL_INLINE bool has_free_subtree_other_than(uint32_t subtree_index) const
			requires (joblet_impl::k_is_multi_domain<settings_t>);

		// multi_domain spill-mask helpers; spill_priority < k_num_priorities or k_any_spill_priority.
		JOBLET_FORCE_INLINE std::atomic<uint64_t>& top_spilled_mask(uint32_t spill_priority)
			requires (joblet_impl::k_is_multi_domain<settings_t>);
		JOBLET_FORCE_INLINE std::atomic<uint64_t>& domain_spilled_mask(uint32_t domain_index, uint32_t spill_priority) const
			requires (joblet_impl::k_is_multi_domain<settings_t>);
		JOBLET_IMPL_INLINE void set_spilled_domain_bit(uint32_t spill_priority, uint32_t subtree_index)
			requires (joblet_impl::k_is_multi_domain<settings_t>);
		JOBLET_IMPL_INLINE void restore_spilled_domain_bit(uint32_t spill_priority, uint32_t subtree_index)
			requires (joblet_impl::k_is_multi_domain<settings_t>);
		JOBLET_IMPL_INLINE bool test_spilled_domain_bit(uint32_t spill_priority, uint32_t subtree_index) const
			requires (joblet_impl::k_is_multi_domain<settings_t>);
		JOBLET_IMPL_INLINE void clear_spilled_top_bit(uint32_t spill_priority, uint32_t domain_index)
			requires (joblet_impl::k_is_multi_domain<settings_t>);
		template<class visit_t>
		JOBLET_IMPL_INLINE bool visit_spilled_subtrees(uint32_t spill_priority, uint32_t start_subtree_index, uint64_t domain_mask, uint32_t excluded_subtree_index, visit_t&& visit)
			requires (joblet_impl::k_is_multi_domain<settings_t>);

		// Memory order for mask loads in try_remove_from_subtree (see k_relaxed_priority_walk).
		static constexpr std::memory_order k_priority_walk_order = settings_t::k_relaxed_priority_walk
			? std::memory_order_relaxed : std::memory_order_acquire;

		// Bit widths that pack subtree index + priority (and entry index + leaf-empty flag +
		// priority in finish_removal_slow) into one 32-bit word.
		// See docs/details/descent_and_tail_calls.md.
		static constexpr uint32_t k_descent_priority_bits = std::bit_width(k_num_priorities - 1);
		static constexpr uint32_t k_descent_priority_mask = (1U << k_descent_priority_bits) - 1;
		static constexpr uint32_t k_finish_entry_shift = k_descent_priority_bits + 1;

		static_assert(k_num_priorities <= k_descent_priority_mask + 1,
			"the packed descent target has too few bits for the priorities");
		static_assert(k_max_subtrees <= (1ULL << (32 - k_descent_priority_bits)),
			"the packed descent target has too few bits for the subtree index");
		static_assert(uint64_t(k_max_subtrees) * k_num_joblets_per_subtree <= (1ULL << (32 - k_finish_entry_shift)),
			"the packed finish word has too few bits for the entry index");

		// Work-mask clear helpers (read-modify-write plus re-check).
		// clear_root_work_mask and clear_set_root_work_mask are force-inlined so hot removal paths
		// stay frameless and GCC IPA-ICF does not merge different num_priorities instantiations.
		JOBLET_FORCE_INLINE void clear_root_work_mask(uint32_t priority, uint32_t subtree_index, const subtree_t& subtree)
			requires (!joblet_impl::k_is_single_subtree<settings_t>);
		JOBLET_FORCE_INLINE void clear_set_root_work_mask(uint32_t priority, uint32_t subtree_index, const subtree_t& subtree)
			requires (!joblet_impl::k_is_single_subtree<settings_t>);
		JOBLET_IMPL_INLINE void clear_work_masks(uint32_t priority, uint32_t subtree_index, leaf_t& leaf_node, uint64_t leaf_node_bit_within_subtree);

		// Removal descent paths.
		// Out-of-line helpers (try_remove_from_root, try_remove_from_priorities, try_remove_masked_slow,
		// drain_local, etc.) keep hot entry points frameless so they exit via tail jumps.
		// See JOBLET_PACK_DESCENT_ARGS in joblet_utils.h and docs/details/masked_removal.md.
		joblet_handle_t try_remove_from_root(thread_context_t& context, uint32_t start_priority, uint64_t start_root_mask)
			requires (!joblet_impl::k_is_single_subtree<settings_t>);
		joblet_handle_t clear_root_work_mask_and_retry(thread_context_t& context, uint32_t priority, uint32_t subtree_index)
			requires (!joblet_impl::k_is_single_subtree<settings_t> && !joblet_impl::k_is_multi_domain<settings_t>);
		joblet_handle_t try_remove_from_priorities(thread_context_t& context, uint32_t start_priority)
			requires (joblet_impl::k_is_single_subtree<settings_t>);
		inline joblet_handle_t try_remove_from_subtree(thread_context_t& context, uint32_t subtree_index);
		template<uint32_t priority>
		JOBLET_FORCE_INLINE joblet_handle_t try_remove_from_subtree_step(thread_context_t& context, subtree_t& subtree, uint32_t subtree_index);
		JOBLET_FORCE_INLINE joblet_handle_t try_remove_masked(thread_context_t& context, uint32_t priority_mask, uint64_t steal_mask);
		template<uint32_t priority>
		JOBLET_FORCE_INLINE joblet_handle_t try_remove_masked_step(thread_context_t& context, subtree_t& subtree, uint32_t subtree_index, uint32_t priority_mask, uint64_t steal_mask);
		JOBLET_FORCE_INLINE joblet_handle_t try_remove_masked_from(thread_context_t& context, uint32_t priority_mask, uint32_t priority, uint64_t steal_mask);
		joblet_handle_t try_remove_masked_slow(thread_context_t& context, uint32_t packed_priority_mask, uint64_t steal_mask)
			requires (!joblet_impl::k_is_single_subtree<settings_t>);
		joblet_handle_t try_remove_masked_spilled(thread_context_t& context, uint32_t priority_mask)
			requires (joblet_impl::k_is_single_subtree<settings_t>);
		template<uint32_t priority>
		JOBLET_FORCE_INLINE uint32_t find_next_masked_priority(subtree_t& subtree, uint32_t subtree_index, uint64_t subtree_index_mask, uint32_t remaining_priority_mask, uint64_t other_subtree_mask, uint64_t outside_subtree_mask, uint32_t& outside_priority, uint64_t& subtree_pending_work_mask, uint64_t& other_subtrees_pending_work_mask);
		joblet_handle_t try_remove_masked_outside(thread_context_t& context, uint32_t priority)
			requires (!joblet_impl::k_is_single_subtree<settings_t>);
		joblet_handle_t try_remove_masked_held(thread_context_t& context, uint32_t packed_priority_mask, uint64_t steal_mask)
			requires (!joblet_impl::k_is_single_subtree<settings_t>);
		template<uint32_t priority>
		JOBLET_FORCE_INLINE joblet_handle_t try_remove_masked_held_step(thread_context_t& context, const subtree_t& subtree, uint32_t packed_priority_mask, uint32_t remaining_priority_mask, uint64_t steal_mask);
		JOBLET_FORCE_INLINE joblet_handle_t try_remove_from_root_at_priority(thread_context_t& context, subtree_t* subtrees, uint32_t priority, uint64_t tree_pending_work_mask, uint64_t subtree_lane_mask)
			requires (!joblet_impl::k_is_single_subtree<settings_t>);

		// Split drain helpers (when k_split_drain is true).
		// Keeps the common removal path frameless; retries and slow finish run out of line via tail jumps.
		// Unsplit variants use _unsplit names instead of constrained overloads for MSVC compatibility.
		// See docs/details/descent_and_tail_calls.md.
#if JOBLET_PACK_DESCENT_ARGS
		joblet_handle_t try_remove_from_subtree_at_priority(thread_context_t& context, uint32_t packed_subtree_index_and_priority, uint64_t subtree_pending_work_mask)
			requires (settings_t::k_split_drain);
		JOBLET_FORCE_INLINE joblet_handle_t try_remove_from_first_leaf(thread_context_t& context, uint32_t packed_subtree_index_and_priority, uint64_t subtree_pending_work_mask, bool is_local_drain)
			requires (settings_t::k_split_drain);
		joblet_handle_t try_remove_from_subtree_at_priority_retry(thread_context_t& context, uint32_t packed_subtree_index_and_priority, uint64_t subtree_pending_work_mask)
			requires (settings_t::k_split_drain);
		joblet_handle_t drain_local_retry(thread_context_t& context, uint32_t packed_subtree_index_and_priority, uint64_t subtree_pending_work_mask)
			requires (settings_t::k_split_drain);
#else
		joblet_handle_t try_remove_from_subtree_at_priority(thread_context_t& context, subtree_t& subtree, uint32_t subtree_index, uint32_t priority, uint64_t subtree_pending_work_mask)
			requires (settings_t::k_split_drain);
		JOBLET_FORCE_INLINE joblet_handle_t try_remove_from_first_leaf(thread_context_t& context, subtree_t& subtree, uint32_t subtree_index, uint32_t priority, uint64_t subtree_pending_work_mask, bool is_local_drain)
			requires (settings_t::k_split_drain);
		joblet_handle_t try_remove_from_subtree_at_priority_retry(thread_context_t& context, subtree_t& subtree, uint32_t subtree_index, uint32_t priority, uint64_t subtree_pending_work_mask)
			requires (settings_t::k_split_drain);
		joblet_handle_t drain_local_retry(thread_context_t& context, subtree_t& subtree, uint32_t subtree_index, uint32_t priority, uint64_t subtree_pending_work_mask)
			requires (settings_t::k_split_drain);
#endif
		JOBLET_FORCE_INLINE bool try_reserve_joblet_in_leaf(thread_context_t& context, leaf_t& leaf_node, uint32_t priority, uint64_t joblet_lane_mask, uint64_t& out_joblet_bit, bool& out_leaf_is_empty)
			requires (settings_t::k_split_drain);
		JOBLET_FORCE_INLINE joblet_handle_t finish_removal(thread_context_t& context, subtree_t& subtree, uint32_t priority, leaf_t& leaf_node, uint32_t entry_index, bool leaf_is_empty, uint32_t leaf_lane_step_mask)
			requires (settings_t::k_split_drain);
		JOBLET_FORCE_INLINE void keep_released_entry(thread_context_t& context, leaf_t& leaf_node, uint32_t entry_index)
			requires (settings_t::k_split_drain);
		joblet_handle_t finish_removal_slow(thread_context_t& context, uint32_t packed_entry)
			requires (settings_t::k_split_drain);

		// Unsplit single-function drain (when k_split_drain is false).
#if JOBLET_PACK_DESCENT_ARGS
		JOBLET_IMPL_INLINE joblet_handle_t try_remove_from_subtree_at_priority_unsplit(thread_context_t& context, uint32_t packed_subtree_index_and_priority, uint64_t subtree_pending_work_mask)
			requires (!settings_t::k_split_drain);
#else
		JOBLET_IMPL_INLINE joblet_handle_t try_remove_from_subtree_at_priority_unsplit(thread_context_t& context, subtree_t& subtree, uint32_t subtree_index, uint32_t priority, uint64_t subtree_pending_work_mask)
			requires (!settings_t::k_split_drain);
#endif

		// Out-of-line bulk steal from a victim subtree into the thief's home subtree (root scan only).
		// See docs/details/bulk_steal.md.
		joblet_handle_t try_bulk_steal_from_subtree(thread_context_t& context, uint32_t victim_subtree_index, uint32_t priority, uint64_t subtree_pending_work_mask)
			requires (!joblet_impl::k_is_single_subtree<settings_t>);
		uint32_t seat_stolen_joblets(const thread_context_t& context, const joblet_handle_t* joblets, uint32_t count, uint32_t priority)
			requires (!joblet_impl::k_is_single_subtree<settings_t>);

		// Out-of-line local drain so try_remove's priority walk stays frameless (see docs/details/descent_and_tail_calls.md).
#if JOBLET_PACK_DESCENT_ARGS
		joblet_handle_t drain_local(thread_context_t& context, uint32_t packed_subtree_index_and_priority, uint64_t subtree_pending_work_mask)
			requires (settings_t::k_split_drain);
		joblet_handle_t drain_local_unsplit(thread_context_t& context, uint32_t packed_subtree_index_and_priority, uint64_t subtree_pending_work_mask)
			requires (!settings_t::k_split_drain);
#else
		joblet_handle_t drain_local(thread_context_t& context, subtree_t& subtree, uint32_t subtree_index, uint32_t priority, uint64_t subtree_pending_work_mask)
			requires (settings_t::k_split_drain);
		joblet_handle_t drain_local_unsplit(thread_context_t& context, subtree_t& subtree, uint32_t subtree_index, uint32_t priority, uint64_t subtree_pending_work_mask)
			requires (!settings_t::k_split_drain);
#endif

		// Free-entry reservation, allocation, and borrow helpers.
		// try_allocate_entry*, try_borrow_free_entry, and try_reserve_free_entries* are force-inlined so callers keep lean frames and tail jumps.
		JOBLET_IMPL_INLINE void clear_free_leaf_mask(subtree_t& subtree, const leaf_t& leaf_node, uint64_t leaf_node_bit_within_subtree);
		JOBLET_IMPL_INLINE void publish_free_leaf(subtree_t& subtree, uint32_t subtree_index, uint64_t leaf_node_bit_within_subtree);
		JOBLET_IMPL_INLINE void clear_free_subtree_mask(uint32_t subtree_index)
			requires (!joblet_impl::k_is_single_subtree<settings_t>);
		JOBLET_IMPL_INLINE bool try_reserve_free_entry(leaf_t& leaf_node, uint64_t joblet_lane_mask, uint32_t& out_joblet_index_within_leaf);
		JOBLET_FORCE_INLINE uint64_t try_reserve_free_entries(leaf_t& leaf_node, uint64_t joblet_lane_mask, uint32_t num_wanted);
		JOBLET_FORCE_INLINE uint64_t try_reserve_free_entries_by_scan(uint32_t subtree_index, uint32_t leaf_lane, uint64_t joblet_lane_mask, uint32_t num_wanted, uint64_t& tried_leaf_node_mask, uint32_t& out_leaf_node_index);
		JOBLET_FORCE_INLINE bool try_allocate_entry_by_scan(uint32_t subtree_index, uint32_t leaf_lane, uint64_t joblet_lane_mask, uint64_t tried_leaf_node_mask, uint32_t& out_joblet_index);
		JOBLET_FORCE_INLINE bool try_allocate_entry(uint32_t subtree_index, uint32_t allocation_hint, uint32_t& out_joblet_index);
		JOBLET_FORCE_INLINE uint32_t try_borrow_free_entry(uint32_t subtree_index, uint32_t allocation_hint)
			requires (!joblet_impl::k_is_single_subtree<settings_t>);

		// Free-entry cache helpers (see docs/details/free_entry_cache.md).
		// release_entry_run is force-inlined so finish_removal_slow stays free of nested calls.
		// The cache take and refill helpers are force-inlined into add_with_empty_cache.
		JOBLET_FORCE_INLINE bool try_take_release_cache_entry(thread_context_t& context, uint32_t subtree_index, uint32_t& out_joblet_index)
			requires (settings_t::k_free_entry_release_cache);
		JOBLET_FORCE_INLINE bool try_refill_free_entry_cache(thread_context_t& context, uint32_t subtree_index, uint32_t& out_joblet_index);
		JOBLET_FORCE_INLINE void release_entry_run(leaf_t* leaf_node, uint64_t entry_mask);
		JOBLET_IMPL_INLINE uint32_t leaf_node_index_of(const leaf_t* leaf_node) const;
		void flush_free_entry_cache(thread_context_t& context);

		// Tag and spill-word conversion helpers (identity when k_joblet_tags is false; see docs/details/joblet_tags.md).
		static joblet_t* address_of(joblet_handle_t joblet);
		static joblet_t& joblet_of(joblet_arg_t joblet);
		static joblet_handle_t handle_of(joblet_arg_t joblet);
		static joblet_arg_t arg_of(joblet_handle_t joblet);
		static uint32_t tag_of(joblet_arg_t joblet);
		static uintptr_t spill_state(uintptr_t next, uint32_t tag);
		static uintptr_t spill_next(uintptr_t state);
		static uint32_t spill_tag(uintptr_t state);
		static joblet_handle_t spilled_handle(joblet_t* joblet, uintptr_t state);

		// Entry publish and work-mask cascade helpers.
		// publish_work_masks_above_leaf runs out of line so the common non-empty-leaf publish stays lean.
		inline void publish_entry(leaf_t& leaf_node, uint32_t joblet_index, joblet_arg_t joblet, uint32_t priority);
		inline void publish_entry(uint32_t joblet_index, joblet_arg_t joblet, uint32_t priority);
		inline void publish_entries(uint32_t leaf_node_index, uint64_t reserved_mask, const joblet_handle_t* joblets, uint32_t priority);
		inline void publish_work_masks(leaf_t& leaf_node, uint32_t leaf_node_index, uint64_t leaf_work_mask, uint32_t priority);
		void publish_work_masks_above_leaf(uint32_t leaf_node_index, uint32_t priority);

		// Add-only publish wrappers that append finish_add() (idle-mask load under k_idle_wake).
		// Member templates so default explicit instantiations do not emit them.
		template<class = void>
		JOBLET_FORCE_INLINE add_result_t publish_entry_for_add(leaf_t& leaf_node, uint32_t joblet_index, joblet_arg_t joblet, uint32_t priority);
		template<class = void>
		JOBLET_FORCE_INLINE add_result_t publish_entry_for_add(uint32_t joblet_index, joblet_arg_t joblet, uint32_t priority);
		template<class = void>
		JOBLET_FORCE_INLINE add_result_t publish_work_masks_for_add(leaf_t& leaf_node, uint32_t leaf_node_index, uint64_t leaf_work_mask, uint32_t priority);
		add_result_t publish_work_masks_above_leaf_for_add(uint32_t leaf_node_index, uint32_t priority)
			requires (settings_t::k_idle_wake);
		template<class = void>
		JOBLET_FORCE_INLINE add_result_t finish_add();

		// In-place cascade for batch add when work continues after publish (avoids a call frame on AArch64).
		JOBLET_FORCE_INLINE void publish_work_masks_above_leaf_in_place(uint32_t leaf_node_index, uint32_t priority);

		// Out-of-line slow add paths so cached single add and single-leaf batch add stay frameless.
		// const context on full-subtree/full-tree paths reflects that they never touch the free-entry cache.
		add_result_t add_with_empty_cache(thread_context_t& context, joblet_arg_t joblet, uint32_t priority);
		add_result_t add_to_full_tree(const thread_context_t& context, joblet_arg_t joblet, uint32_t priority, uint32_t subtree_index);
		add_result_t add_to_full_subtree(const thread_context_t& context, joblet_arg_t joblet, uint32_t priority, uint32_t subtree_index)
			requires (!joblet_impl::k_is_single_subtree<settings_t>);
		add_result_t add_batch_to_full_leaf(const thread_context_t& context, const joblet_handle_t* joblets, uint32_t count, uint32_t priority, uint32_t subtree_index, uint32_t leaf_lane, uint64_t joblet_lane_mask);

		// Spill-list management, eviction, and spill drain helpers (see docs/details/spill_list.md).
		// evict_or_spill_joblet and try_remove_spilled_joblet_on_miss stay out of line for tail jumps.
		inline bool has_spilled_work() const;
		JOBLET_IMPL_INLINE void spill_joblet(joblet_arg_t joblet, uint32_t priority, uint32_t subtree_index);
		JOBLET_IMPL_INLINE static void move_spilled_joblets_to_drain_list(subtree_t& subtree, uint32_t priority);
		JOBLET_IMPL_INLINE void increase_spilled_count(subtree_t& subtree, uint32_t subtree_index, uint32_t priority, uint32_t num_joblets);
		JOBLET_IMPL_INLINE static void decrease_spilled_count(subtree_t& subtree, uint32_t priority, uint32_t num_joblets);
		JOBLET_IMPL_INLINE void clear_spilled_priority_bit(subtree_t& subtree, uint32_t subtree_index, uint32_t priority)
			requires (!joblet_impl::k_is_single_subtree<settings_t>);
		JOBLET_IMPL_INLINE void clear_spilled_subtree_bit(subtree_t& subtree, uint32_t subtree_index)
			requires (!joblet_impl::k_is_single_subtree<settings_t>);
		JOBLET_FORCE_INLINE joblet_handle_t pop_claimed_spilled_joblet(subtree_t& subtree, uint32_t subtree_index, uint32_t priority, uint32_t& out_priority);
		JOBLET_IMPL_INLINE joblet_handle_t try_pop_spilled_joblet(uint32_t subtree_index, uint32_t& out_priority);
		JOBLET_IMPL_INLINE joblet_handle_t try_pop_spilled_joblet_anywhere(uint32_t subtree_index, uint32_t& out_priority);
		// Force-inlined into evict_or_spill_joblet outside x64; kept out of line on x64.
		JOBLET_IMPL_RESERVE_JOBLET_INLINE uint32_t try_reserve_joblet_at_priority(uint32_t priority, uint32_t subtree_index, joblet_handle_t& out_joblet);
		add_result_t evict_or_spill_joblet(joblet_arg_t joblet, uint32_t priority, uint32_t subtree_index);
		JOBLET_IMPL_INLINE bool try_give_entry_to_spilled_joblet(uint32_t subtree_index, uint32_t entry_index);
		joblet_handle_t try_remove_spilled_joblet(uint32_t subtree_index);
		joblet_handle_t try_remove_spilled_joblet_on_miss(const thread_context_t& context);

		// Resident and spilled boost helpers (see docs/details/boost.md).
		JOBLET_IMPL_INLINE uint32_t boost_resident_joblets(boost_context_t& context, uint32_t priority, uint32_t num_joblets)
			requires (num_priorities > joblet_impl::k_first_boosted_priority);
		JOBLET_IMPL_INLINE uint32_t boost_spilled_joblets(boost_context_t& context, uint32_t priority, uint32_t num_joblets)
			requires (num_priorities > joblet_impl::k_first_boosted_priority);
		JOBLET_IMPL_INLINE uint32_t boost_resident_joblets_in_range(uint32_t priority, uint32_t begin_entry_index, uint32_t end_entry_index, uint32_t num_joblets, uint32_t& last_boosted_entry_index)
			requires (num_priorities > joblet_impl::k_first_boosted_priority);
		JOBLET_IMPL_INLINE uint32_t boost_resident_joblets_in_subtree(uint32_t priority, uint32_t subtree_index, uint32_t begin_entry_index, uint32_t last_entry_index, uint32_t num_joblets, uint32_t& last_boosted_entry_index)
			requires (num_priorities > joblet_impl::k_first_boosted_priority && joblet_impl::k_is_multi_domain<settings_t>);

		// Starved-removal helpers (out of line so try_remove tail-jumps; see docs/details/starved_removal.md).
		joblet_handle_t try_remove_starved(thread_context_t& context)
			requires (settings_t::k_starved_removal_period != 0);
		joblet_handle_t try_remove_starved_masked(thread_context_t& context, uint32_t priority_mask, uint64_t steal_mask)
			requires (settings_t::k_starved_removal_period != 0);
		JOBLET_FORCE_INLINE uint32_t choose_starved_priority(thread_context_t& context, uint32_t priority_mask, uint64_t subtree_mask)
			requires (settings_t::k_starved_removal_period != 0);
		JOBLET_FORCE_INLINE joblet_handle_t serve_starved_priority(thread_context_t& context, uint32_t priority, uint64_t subtree_mask, bool is_one_priority)
			requires (settings_t::k_starved_removal_period != 0);
		JOBLET_IMPL_INLINE joblet_handle_t try_remove_starved_spilled(thread_context_t& context, uint32_t priority, uint64_t subtree_mask)
			requires (settings_t::k_starved_removal_period != 0);
		JOBLET_IMPL_INLINE joblet_handle_t try_remove_starved_resident(thread_context_t& context, uint32_t priority, uint64_t subtree_mask, bool is_one_priority)
			requires (settings_t::k_starved_removal_period != 0);

		// Per-priority spill pops shared by starved removal and masked removal.
		JOBLET_IMPL_INLINE joblet_handle_t try_pop_spilled_joblet_at_priority(uint32_t subtree_index, uint32_t priority);
		JOBLET_IMPL_INLINE joblet_handle_t try_pop_spilled_joblet_at_priority_anywhere(uint32_t subtree_index, uint32_t priority, uint64_t subtree_mask);

		// Distinct empty placeholder types for omitted root members in single_subtree.
		// Separate tags let JOBLET_NO_UNIQUE_ADDRESS overlap them with zero size.
		template<uint32_t tag>
		struct no_root_member_t
		{
		};

		// Alignment for root-level members (1 byte when omitted in single_subtree).
		static constexpr size_t k_root_member_alignment = k_single_subtree ? 1 : k_false_sharing_size;

		// Embedded subtree for single_subtree so add and try_remove use a fixed offset with no pointer load.
		// Placed first so the subtree starts on line 0 and the empty fallback takes no space elsewhere.
		JOBLET_NO_UNIQUE_ADDRESS std::conditional_t<k_single_subtree, subtree_t, no_root_member_t<0>> m_inline_subtree = {};

		// One cache-line-aligned root work mask per priority to avoid false sharing across priorities.
		struct alignas(k_false_sharing_size) root_work_mask_t
		{
			std::atomic<uint64_t> mask{0};
		};

		// Bitmask of subtrees (or domains in multi_domain) with work at each priority.
		// Omitted in single_subtree, where subtree masks are the top level.
		JOBLET_NO_UNIQUE_ADDRESS std::conditional_t<k_single_subtree, no_root_member_t<1>, root_work_mask_t[k_num_priorities]> m_pending_work_mask = {};

		// Bitmask of subtrees (or domains) that may hold spilled joblets at any priority.
		// Read on every successful removal, so it sits on its own cache line away from root work masks.
		// Uses a bitmask rather than a counter so a full tree keeps bits set and avoids cache-line
		// ping-pong (see docs/details/spill_list.md). Omitted in single_subtree.
		alignas(k_root_member_alignment) JOBLET_NO_UNIQUE_ADDRESS std::conditional_t<k_single_subtree, no_root_member_t<2>, std::atomic<uint64_t>> m_spilled_subtree_mask = {};

		// Per-priority spilled masks read by contains_below() and boost_n(). Shares the spill line above.
		JOBLET_NO_UNIQUE_ADDRESS std::conditional_t<k_single_subtree, no_root_member_t<3>, std::atomic<uint64_t>[k_num_priorities]> m_spilled_subtree_mask_by_priority = {};

		// Bitmask of subtrees (or domains) with at least one free leaf, read by borrow scans.
		// Updated only on empty-to-non-empty and non-empty-to-empty transitions, so a non-full tree
		// never dirties this line (see docs/details/free_mask_invariant.md).
		alignas(k_root_member_alignment) JOBLET_NO_UNIQUE_ADDRESS std::conditional_t<k_single_subtree, no_root_member_t<4>, std::atomic<uint64_t>> m_free_subtree_mask = {};

		// Bitmask of idle subtrees (or domains) on its own cache line; omitted when k_idle_wake is false.
		struct alignas(k_false_sharing_size) idle_subtree_mask_t
		{
			std::atomic<uint64_t> mask{0};
		};

		struct no_idle_subtree_mask_t
		{
		};

		JOBLET_NO_UNIQUE_ADDRESS std::conditional_t<settings_t::k_idle_wake, idle_subtree_mask_t, no_idle_subtree_mask_t> m_idle_subtree_mask;

		// Read-only fields after construction, isolated on their own cache line.
		// In single_subtree, m_subtrees points to m_inline_subtree so generic loops need no branch.
		alignas(k_false_sharing_size) subtree_t* m_subtrees = nullptr;
		leaf_t* m_leaf_nodes = nullptr;
		joblet_handle_t* m_joblets = nullptr;

		uint32_t m_num_subtrees = 0;
		uint32_t m_num_leaf_nodes = 0;
		uint32_t m_num_joblets = 0;

		// True if the destructor frees the payload; false for make() trees and invalid trees.
		bool m_owns_payload = false;

		// Read-only multi_domain arrays and lookup tables; empty in other topologies.
		struct domain_tables_t
		{
			domain_t* domains = nullptr;
			// High bits hold domain index; low 6 bits hold local index within the domain.
			uint16_t* subtree_domain_map = nullptr;
			// Flat index of the first subtree in each domain.
			uint16_t* domain_first_subtree = nullptr;
			uint32_t num_domains = 0;
		};

		JOBLET_NO_UNIQUE_ADDRESS std::conditional_t<k_multi_domain, domain_tables_t, no_root_member_t<5>> m_domain_tables = {};

#if defined(JOBLET_HAS_ASSERT_CHECKS)
		// Monotonic non-zero ID set on construction and cleared on destruction to catch stale contexts.
		uint64_t m_generation = 0;
#endif

		// Round-robin counter for thread context registration.
		alignas(k_false_sharing_size) std::atomic<uint32_t> m_num_registered_threads{0};

#if defined(JOBLET_HAS_ASSERT_CHECKS)
		// Count of bound thread contexts not yet flushed; asserted 0 in ~joblet_tree_t().
		std::atomic<uint32_t> m_num_unflushed_contexts{0};
#endif

		// Contexts read m_num_subtrees, m_num_registered_threads, and debug generation counters directly.
		friend class joblet_thread_context_t<num_priorities, settings_t>;
#if defined(JOBLET_HAS_ASSERT_CHECKS)
		friend class joblet_boost_context_t<num_priorities, settings_t>;
#endif
	};
}

// Include all implementation headers once, after joblet_tree_t is complete.
// In extern template mode (JOBLET_EXTERN_TEMPLATE without JOBLET_EXTERN_TEMPLATE_IMPL),
// consumer translation units include only layout and hot entry headers; cold headers compile
// only in the explicit instantiation translation unit.
#include "joblet/impl/joblet_tree.layout.impl.h"
#include "joblet/impl/joblet_tree.removal.impl.h"
#if !defined(JOBLET_EXTERN_TEMPLATE) || defined(JOBLET_EXTERN_TEMPLATE_IMPL)
	#include "joblet/impl/joblet_tree.drain.impl.h"
#endif
#include "joblet/impl/joblet_tree.add.impl.h"
#if !defined(JOBLET_EXTERN_TEMPLATE) || defined(JOBLET_EXTERN_TEMPLATE_IMPL)
	#include "joblet/impl/joblet_tree.spill.impl.h"
	#include "joblet/impl/joblet_tree.starved_removal.impl.h"
#endif
#include "joblet/impl/joblet_tree.masked_removal.impl.h"
#if !defined(JOBLET_EXTERN_TEMPLATE) || defined(JOBLET_EXTERN_TEMPLATE_IMPL)
	#include "joblet/impl/joblet_tree.boost.impl.h"
	#include "joblet/impl/joblet_thread_context.impl.h"
	#include "joblet/impl/joblet_boost_context.impl.h"
#endif

// Remove internal impl macros so callers do not see them.
#undef JOBLET_IMPL_DESCENT_TARGET_PARAMS
#undef JOBLET_IMPL_DESCENT_TARGET_ARGS
#undef JOBLET_IMPL_DESCENT_TARGET_FORWARD
#undef JOBLET_IMPL_DESCENT_TARGET_UNPACK
#undef JOBLET_IMPL_DESCENT_TARGET_UNPACK_SUBTREE
#undef JOBLET_IMPL_DESCENT_TARGET_SUBTREE
#undef JOBLET_IMPL_COUNT_CASCADE
#undef JOBLET_IMPL_RESERVE_JOBLET_INLINE
#undef JOBLET_IMPL_INLINE

/// Declares extern template instantiations for a 1-priority or 2-priority tree and its thread context.
/// Use in a shared header with JOBLET_EXTERN_TEMPLATE defined.
#define JOBLET_EXTERN_TREE_NO_BOOST(num_priorities, ...) \
	extern template class joblet::joblet_tree_t<num_priorities, __VA_ARGS__>; \
	extern template class joblet::joblet_thread_context_t<num_priorities, __VA_ARGS__>

/// Declares extern template instantiations for a tree, its thread context, and its boost context.
/// Use in a shared header with JOBLET_EXTERN_TEMPLATE defined.
#define JOBLET_EXTERN_TREE(num_priorities, ...) \
	JOBLET_EXTERN_TREE_NO_BOOST(num_priorities, __VA_ARGS__); \
	extern template class joblet::joblet_boost_context_t<num_priorities, __VA_ARGS__>

/// Explicitly instantiates a 1-priority or 2-priority tree and its thread context.
/// Use in one source file with JOBLET_EXTERN_TEMPLATE_IMPL defined before joblet_tree.h.
#define JOBLET_INSTANTIATE_TREE_NO_BOOST(num_priorities, ...) \
	template class joblet::joblet_tree_t<num_priorities, __VA_ARGS__>; \
	template class joblet::joblet_thread_context_t<num_priorities, __VA_ARGS__>

/// Explicitly instantiates a tree, its thread context, and its boost context.
/// Use in one source file with JOBLET_EXTERN_TEMPLATE_IMPL defined before joblet_tree.h.
#define JOBLET_INSTANTIATE_TREE(num_priorities, ...) \
	JOBLET_INSTANTIATE_TREE_NO_BOOST(num_priorities, __VA_ARGS__); \
	template class joblet::joblet_boost_context_t<num_priorities, __VA_ARGS__>
