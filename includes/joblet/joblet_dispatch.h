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

/// \file
/// Runtime multi-ISA dispatch for a 4-priority joblet tree.
///
/// Link against joblet::dispatch and include this header instead of joblet/joblet_tree.h.
/// The library compiles two ISA builds in separate translation units: a portable build
/// for the base target ABI, and a fast build for a higher ISA tier (armv8.2-a+rcpc on
/// Android arm64, x86-64-v3 on x86-64). Load-time setup reads CPU features and selects
/// the fastest build that the current processor supports.
///
/// Each build provides two topologies: single_domain (up to 64 subtrees) and multi_domain
/// (up to 4096 subtrees across up to 64 domains). Constructors and initialize overloads
/// that take domain sizes select multi_domain.
///
/// Do not include joblet/joblet_tree.h in translation units that include this header.
/// Otherwise, the compiler creates a third tree copy with caller flags.

#include "joblet/joblet.h"
#include "joblet/joblet_priority.h"
#include "joblet/joblet_tree_stats.h"
#include "joblet/joblet_utils.h"
#include "joblet/joblet_version.h"

#include <cstddef>
#include <cstdint>
#include <new>

namespace joblet
{
	/// Priority count that the dispatched tree supports.
	inline constexpr uint32_t k_dispatch_num_priorities = 4;

	/// Priority mask that selects every priority in the dispatched tree.
	inline constexpr uint32_t k_dispatch_all_priorities_mask = (1U << k_dispatch_num_priorities) - 1;

	/// Steal mask that selects every subtree, or every domain in a multi_domain tree.
	inline constexpr uint64_t k_dispatch_all_subtrees_mask = ~0ULL;

	/// Selects the tree layout of a dispatch table.
	/// single_domain holds up to 64 subtrees under one root mask.
	/// multi_domain adds a domain level for up to 64 domains of up to 64 subtrees each.
	/// Use multi_domain when a system has more than 64 threads or to group subtrees by cache cluster.
	/// See k_topology in joblet/joblet_tree_settings.h.
	enum class joblet_dispatch_topology_t : uint32_t
	{
		single_domain,	///< Three levels (leaf, subtree, root) for up to 64 subtrees.
		multi_domain,	///< Four levels (leaf, subtree, domain, top) for up to 4096 subtrees.
	};

	/// Stats layout shared by both portable and fast builds.
	using joblet_dispatch_stats_t = joblet_tree_stats_t<k_dispatch_num_priorities>;

	/// CPU features that decide between the portable and fast builds.
	/// On AArch64, arm_lse marks ARMv8.1 LSE atomics and arm_rcpc marks ARMv8.2 RCpc loads.
	/// On x86-64, x86_64_v3 marks x86-64-v3 support (POPCNT, SSE4.2, AVX, AVX2, BMI1, BMI2,
	/// FMA, F16C, LZCNT, MOVBE, and OS YMM state).
	struct joblet_cpu_features_t
	{
		bool arm_lse = false;		///< ARMv8.1 LSE atomic instructions.
		bool arm_rcpc = false;		///< ARMv8.2 RCpc acquire loads.
		bool x86_64_v3 = false;		///< x86-64-v3 ISA feature set.
	};

	/// Function pointers and storage requirements for one ISA build and topology.
	/// Each function pointer targets a translation unit compiled for that ISA tier.
	struct joblet_dispatch_table_t
	{
		/// Build name ("portable" or "fast").
		const char* name;

		/// CPU features that a processor must support to run this build without SIGILL.
		joblet_cpu_features_t required_features;

		/// Tree topology for this table.
		joblet_dispatch_topology_t topology;

		/// Maximum subtree count for this table.
		uint32_t max_subtrees;

		/// Buffer alignment in bytes for the tree.
		size_t tree_alignment;

		/// Storage size in bytes for a dispatched thread context.
		size_t thread_context_size;

		/// Storage alignment in bytes for a dispatched thread context.
		size_t thread_context_alignment;

		/// Storage size in bytes for a dispatched boost context.
		size_t boost_context_size;

		/// Storage alignment in bytes for a dispatched boost context.
		size_t boost_context_alignment;

		/// Returns the byte size for a tree with num_subtrees subtrees.
		size_t (*calculate_tree_size)(uint32_t num_subtrees);

		/// Constructs a tree in caller-owned buffer.
		void* (*make_tree)(void* buffer, size_t buffer_size, uint32_t num_subtrees);

		/// Destroys a tree created by make_tree.
		void (*destroy_tree)(void* tree);

		/// Returns true if tree holds at least one subtree.
		bool (*is_tree_valid)(const void* tree);

		/// Returns true if tree holds work at any priority in priority_mask.
		bool (*contains)(const void* tree, uint32_t priority_mask);

		/// Returns true when tree holds no work, and false otherwise.
		bool (*empty)(const void* tree);

		/// Returns true if tree holds work with a higher priority than priority.
		bool (*contains_below)(const void* tree, uint32_t priority);

		/// Returns a snapshot of internal stats for tree.
		joblet_dispatch_stats_t (*get_stats)(const void* tree);

		/// Returns the byte size for a multi_domain tree; nullptr in a single_domain table.
		size_t (*calculate_tree_size_for_domains)(const uint32_t* domain_sizes, uint32_t num_domains);

		/// Constructs a multi_domain tree in caller-owned buffer; nullptr in a single_domain table.
		void* (*make_tree_for_domains)(void* buffer, size_t buffer_size, const uint32_t* domain_sizes, uint32_t num_domains);

		/// Placement-constructs an unbound thread context in storage.
		void (*construct_thread_context)(void* storage);

		/// Destroys a thread context constructed by construct_thread_context.
		void (*destroy_thread_context)(void* context);

		/// Binds a thread context to tree with round-robin subtree placement.
		bool (*initialize_thread_context)(void* context, void* tree);

		/// Binds a thread context to subtree_index in tree.
		bool (*initialize_thread_context_at)(void* context, void* tree, uint32_t subtree_index);

		/// Returns true if context binds to a valid tree.
		bool (*is_thread_context_valid)(const void* context);

		/// Flushes cached free entries of context back to its tree.
		void (*flush_thread_context)(void* context);

		/// Placement-constructs an unbound boost context in storage.
		void (*construct_boost_context)(void* storage);

		/// Destroys a boost context constructed by construct_boost_context.
		void (*destroy_boost_context)(void* context);

		/// Binds a boost context to tree.
		bool (*initialize_boost_context)(void* context, void* tree);

		/// Returns true if boost context binds to a valid tree.
		bool (*is_boost_context_valid)(const void* context);

		/// Adds one joblet at priority.
		void (*add)(void* tree, void* context, joblet_t& joblet, uint32_t priority);

		/// Adds a batch of count joblets at priority.
		void (*add_batch)(void* tree, void* context, joblet_t* const* joblets, uint32_t count, uint32_t priority);

		/// Removes one joblet at the highest available priority, or returns nullptr.
		joblet_t* (*try_remove)(void* tree, void* context);

		/// Removes one joblet matching priority_mask and steal_mask, or returns nullptr.
		joblet_t* (*try_remove_masked)(void* tree, void* context, uint32_t priority_mask, uint64_t steal_mask);

		/// Performs the final masked removal check before a worker parks.
		joblet_t* (*try_remove_final)(void* tree, void* context, uint32_t priority_mask, uint64_t steal_mask);

		/// Raises lower-priority joblets by one priority, up to num_joblets per priority.
		uint32_t (*boost_n)(void* tree, void* boost_context, uint32_t num_joblets);
	};

	/// Reads the CPU features that the current processor supports at run time.
	joblet_cpu_features_t detect_cpu_features() noexcept;

	/// Returns true if features satisfy every requirement in table.
	bool can_run_dispatch_table(const joblet_dispatch_table_t& table, const joblet_cpu_features_t& features) noexcept;

	/// Returns the portable dispatch table for topology, which runs on every CPU of the target ABI.
	const joblet_dispatch_table_t& get_portable_dispatch_table(joblet_dispatch_topology_t topology = joblet_dispatch_topology_t::single_domain) noexcept;

	/// Returns the fast dispatch table for topology, compiled for the higher ISA tier when enabled.
	const joblet_dispatch_table_t& get_fast_dispatch_table(joblet_dispatch_topology_t topology = joblet_dispatch_topology_t::single_domain) noexcept;

	/// Selects the fastest dispatch table for topology that features can run.
	const joblet_dispatch_table_t& select_dispatch_table(const joblet_cpu_features_t& features, joblet_dispatch_topology_t topology = joblet_dispatch_topology_t::single_domain) noexcept;

	/// Returns the load-time selected dispatch table for topology on the current CPU.
	/// Both topologies come from the same ISA build.
	const joblet_dispatch_table_t& get_dispatch_table(joblet_dispatch_topology_t topology = joblet_dispatch_topology_t::single_domain) noexcept;

	class joblet_dispatch_thread_context_t;
	class joblet_dispatch_boost_context_t;

	/// Owns a dispatched tree instance for one ISA table.
	/// This class caches hot-path function pointers on the object so add and try_remove
	/// pay one load and one indirect call.
	/// Flush or destroy every context for this tree before you call release or destroy the tree.
	class joblet_dispatch_tree_t
	{
	public:
		/// Constructs an empty tree. Call initialize before use.
		joblet_dispatch_tree_t() = default;

		/// Constructs a single_domain tree with the load-time selected dispatch table.
		/// Check is_valid after construction.
		explicit joblet_dispatch_tree_t(uint32_t num_subtrees)
		{
			initialize(num_subtrees);
		}

		/// Constructs a tree with an explicit dispatch table and subtree count.
		/// Check is_valid after construction.
		joblet_dispatch_tree_t(const joblet_dispatch_table_t& table, uint32_t num_subtrees)
		{
			initialize(table, num_subtrees);
		}

		/// Constructs a multi_domain tree with the load-time selected dispatch table.
		/// Check is_valid after construction.
		joblet_dispatch_tree_t(const uint32_t* domain_sizes, uint32_t num_domains)
		{
			initialize(domain_sizes, num_domains);
		}

		/// Constructs a multi_domain tree with an explicit dispatch table.
		/// Check is_valid after construction.
		joblet_dispatch_tree_t(const joblet_dispatch_table_t& table, const uint32_t* domain_sizes, uint32_t num_domains)
		{
			initialize(table, domain_sizes, num_domains);
		}

		/// Destroys the underlying tree and frees its aligned buffer.
		~joblet_dispatch_tree_t()
		{
			release();
		}

		joblet_dispatch_tree_t(const joblet_dispatch_tree_t&) = delete;
		joblet_dispatch_tree_t& operator=(const joblet_dispatch_tree_t&) = delete;

		/// Initializes a single_domain tree with the load-time selected dispatch table.
		bool initialize(uint32_t num_subtrees)
		{
			return initialize(get_dispatch_table(), num_subtrees);
		}

		/// Initializes a tree with table and num_subtrees, and releases any previous tree first.
		/// With a multi_domain table, this call groups subtrees into domains of 64, with any
		/// remainder in the last domain. Returns true if the new tree is valid.
		bool initialize(const joblet_dispatch_table_t& table, uint32_t num_subtrees)
		{
			release();
			bind_table(table);

			const size_t buffer_size = table.calculate_tree_size(num_subtrees);
			void* buffer = ::operator new(buffer_size, std::align_val_t(table.tree_alignment), std::nothrow);
			if (buffer == nullptr)
				return false;

			m_tree = table.make_tree(buffer, buffer_size, num_subtrees);
			return finish_initialize(buffer);
		}

		/// Initializes a multi_domain tree with the load-time selected dispatch table.
		bool initialize(const uint32_t* domain_sizes, uint32_t num_domains)
		{
			return initialize(get_dispatch_table(joblet_dispatch_topology_t::multi_domain), domain_sizes, num_domains);
		}

		/// Initializes a multi_domain tree with num_domains domains of domain_sizes[N] subtrees each.
		/// Subtrees in each domain occupy consecutive flat indices so callers can map domains to
		/// cache clusters. num_domains and each domain size must be in [1, 64].
		/// Releases any previous tree first. Returns true if the tree is valid, or false for a
		/// single_domain table or invalid arguments.
		bool initialize(const joblet_dispatch_table_t& table, const uint32_t* domain_sizes, uint32_t num_domains)
		{
			release();
			bind_table(table);

			if (table.make_tree_for_domains == nullptr)
				return false;

			const size_t buffer_size = table.calculate_tree_size_for_domains(domain_sizes, num_domains);
			void* buffer = ::operator new(buffer_size, std::align_val_t(table.tree_alignment), std::nothrow);
			if (buffer == nullptr)
				return false;

			m_tree = table.make_tree_for_domains(buffer, buffer_size, domain_sizes, num_domains);
			return finish_initialize(buffer);
		}

		/// Destroys the underlying tree and frees its buffer.
		/// Flush or destroy every context for this tree before you call release.
		void release()
		{
			if (m_tree == nullptr)
				return;

			m_table->destroy_tree(m_tree);
			::operator delete(m_tree, std::align_val_t(m_table->tree_alignment));

			m_tree = nullptr;
		}

		/// Returns true if the tree holds subtrees and can accept threads and work.
		bool is_valid() const
		{
			return m_tree != nullptr && m_table->is_tree_valid(m_tree);
		}

		/// Returns the active dispatch table, or nullptr if this tree has no table yet.
		const joblet_dispatch_table_t* get_table() const
		{
			return m_table;
		}

		/// Returns true if the tree holds work at any priority in priority_mask.
		bool contains(uint32_t priority_mask = k_dispatch_all_priorities_mask) const
		{
			return m_tree != nullptr && m_table->contains(m_tree, priority_mask);
		}

		/// Returns true when the tree holds no work, and false otherwise.
		/// Best effort and read-only: true may be a false positive under concurrent activity.
		bool empty() const
		{
			return m_tree == nullptr || m_table->empty(m_tree);
		}

		/// Returns true if the tree holds work with a higher priority than priority.
		bool contains_below(uint32_t priority) const
		{
			return m_tree != nullptr && m_table->contains_below(m_tree, priority);
		}

		/// Returns internal stats for the tree.
		/// Flush every thread context before you call get_stats so the counts balance.
		joblet_dispatch_stats_t get_stats() const
		{
			if (m_tree == nullptr)
				return joblet_dispatch_stats_t{};

			return m_table->get_stats(m_tree);
		}

		/// Adds one joblet at priority.
		inline void add(joblet_dispatch_thread_context_t& context, joblet_t& joblet, uint32_t priority);

		/// Adds a batch of count joblets at priority.
		inline void add(joblet_dispatch_thread_context_t& context, joblet_t* const* joblets, uint32_t count, uint32_t priority);

		/// Removes and returns one joblet at the highest available priority, or nullptr if none exists.
		inline joblet_t* try_remove(joblet_dispatch_thread_context_t& context);

		/// Removes and returns one joblet that matches priority_mask and steal_mask, or nullptr if none exists.
		inline joblet_t* try_remove(joblet_dispatch_thread_context_t& context, uint32_t priority_mask, uint64_t steal_mask = k_dispatch_all_subtrees_mask);

		/// Performs the final masked removal check before a worker parks.
		inline joblet_t* try_remove_final(joblet_dispatch_thread_context_t& context, uint32_t priority_mask, uint64_t steal_mask = k_dispatch_all_subtrees_mask);

		/// Raises lower-priority joblets by one priority, up to num_joblets per priority.
		/// Returns the number of joblets that boost_n raises.
		inline uint32_t boost_n(joblet_dispatch_boost_context_t& context, uint32_t num_joblets);

	private:
		// Caches the hot-path function pointers from table on this object.
		void bind_table(const joblet_dispatch_table_t& table)
		{
			m_table = &table;
			m_add = table.add;
			m_add_batch = table.add_batch;
			m_try_remove = table.try_remove;
			m_try_remove_masked = table.try_remove_masked;
		}

		// Frees buffer if tree construction fails, and returns whether the tree is valid.
		bool finish_initialize(void* buffer)
		{
			if (m_tree == nullptr)
			{
				::operator delete(buffer, std::align_val_t(m_table->tree_alignment));
				return false;
			}

			return m_table->is_tree_valid(m_tree);
		}

		void (*m_add)(void* tree, void* context, joblet_t& joblet, uint32_t priority) = nullptr;
		void (*m_add_batch)(void* tree, void* context, joblet_t* const* joblets, uint32_t count, uint32_t priority) = nullptr;
		joblet_t* (*m_try_remove)(void* tree, void* context) = nullptr;
		joblet_t* (*m_try_remove_masked)(void* tree, void* context, uint32_t priority_mask, uint64_t steal_mask) = nullptr;
		void* m_tree = nullptr;
		const joblet_dispatch_table_t* m_table = nullptr;

		friend class joblet_dispatch_thread_context_t;
		friend class joblet_dispatch_boost_context_t;
	};

	/// Owns a dispatched thread context whose layout matches the ISA table of its tree.
	/// Give each worker thread its own context. Do not share a context across threads.
	class joblet_dispatch_thread_context_t
	{
	public:
		/// Constructs an unbound context. Call initialize before use.
		joblet_dispatch_thread_context_t() = default;

		/// Constructs a context and binds it to tree with round-robin subtree placement.
		explicit joblet_dispatch_thread_context_t(joblet_dispatch_tree_t& tree)
		{
			initialize(tree);
		}

		/// Constructs a context and binds it to subtree_index in tree.
		joblet_dispatch_thread_context_t(joblet_dispatch_tree_t& tree, uint32_t subtree_index)
		{
			initialize(tree, subtree_index);
		}

		/// Flushes cached free entries and frees the context buffer.
		~joblet_dispatch_thread_context_t()
		{
			reset();
		}

		joblet_dispatch_thread_context_t(const joblet_dispatch_thread_context_t&) = delete;
		joblet_dispatch_thread_context_t& operator=(const joblet_dispatch_thread_context_t&) = delete;

		/// Binds this context to tree with round-robin subtree placement.
		/// Allocates or replaces the context buffer if tree uses a different dispatch table.
		bool initialize(joblet_dispatch_tree_t& tree)
		{
			if (!ensure_storage(tree))
				return false;

			return m_table->initialize_thread_context(m_context, tree.m_tree);
		}

		/// Binds this context to subtree_index in tree.
		/// Allocates or replaces the context buffer if tree uses a different dispatch table.
		bool initialize(joblet_dispatch_tree_t& tree, uint32_t subtree_index)
		{
			if (!ensure_storage(tree))
				return false;

			return m_table->initialize_thread_context_at(m_context, tree.m_tree, subtree_index);
		}

		/// Returns true if this context holds a binding to a valid tree.
		bool is_valid() const
		{
			return m_context != nullptr && m_table->is_thread_context_valid(m_context);
		}

		/// Returns cached free entries held by this context to its tree.
		/// Call flush before a thread parks, before you release the tree, or before get_stats.
		void flush()
		{
			if (m_context != nullptr)
				m_table->flush_thread_context(m_context);
		}

	private:
		bool ensure_storage(const joblet_dispatch_tree_t& tree)
		{
			if (tree.m_table == nullptr || tree.m_tree == nullptr)
			{
				reset();
				return false;
			}

			if (m_context != nullptr && m_table == tree.m_table)
				return true;

			reset();

			const joblet_dispatch_table_t& table = *tree.m_table;
			void* storage = ::operator new(table.thread_context_size, std::align_val_t(table.thread_context_alignment), std::nothrow);
			if (storage == nullptr)
				return false;

			table.construct_thread_context(storage);
			m_table = &table;
			m_context = storage;
			return true;
		}

		void reset()
		{
			if (m_context == nullptr)
				return;

			m_table->destroy_thread_context(m_context);
			::operator delete(m_context, std::align_val_t(m_table->thread_context_alignment));

			m_context = nullptr;
			m_table = nullptr;
		}

		void* m_context = nullptr;
		const joblet_dispatch_table_t* m_table = nullptr;

		friend class joblet_dispatch_tree_t;
	};

	/// Owns a dispatched boost context whose layout matches the ISA table of its tree.
	/// Give each heartbeat thread its own context. Do not share a context across threads.
	class joblet_dispatch_boost_context_t
	{
	public:
		/// Constructs an unbound boost context. Call initialize before use.
		joblet_dispatch_boost_context_t() = default;

		/// Constructs a boost context and binds it to tree.
		explicit joblet_dispatch_boost_context_t(joblet_dispatch_tree_t& tree)
		{
			initialize(tree);
		}

		/// Destroys the boost context and frees its aligned buffer.
		~joblet_dispatch_boost_context_t()
		{
			reset();
		}

		joblet_dispatch_boost_context_t(const joblet_dispatch_boost_context_t&) = delete;
		joblet_dispatch_boost_context_t& operator=(const joblet_dispatch_boost_context_t&) = delete;

		/// Binds this boost context to tree and resets its boost state.
		/// Allocates or replaces the context buffer if tree uses a different dispatch table.
		bool initialize(joblet_dispatch_tree_t& tree)
		{
			if (!ensure_storage(tree))
				return false;

			return m_table->initialize_boost_context(m_context, tree.m_tree);
		}

		/// Returns true if this boost context holds a binding to a valid tree.
		bool is_valid() const
		{
			return m_context != nullptr && m_table->is_boost_context_valid(m_context);
		}

	private:
		bool ensure_storage(const joblet_dispatch_tree_t& tree)
		{
			if (tree.m_table == nullptr || tree.m_tree == nullptr)
			{
				reset();
				return false;
			}

			if (m_context != nullptr && m_table == tree.m_table)
				return true;

			reset();

			const joblet_dispatch_table_t& table = *tree.m_table;
			void* storage = ::operator new(table.boost_context_size, std::align_val_t(table.boost_context_alignment), std::nothrow);
			if (storage == nullptr)
				return false;

			table.construct_boost_context(storage);
			m_table = &table;
			m_context = storage;
			return true;
		}

		void reset()
		{
			if (m_context == nullptr)
				return;

			m_table->destroy_boost_context(m_context);
			::operator delete(m_context, std::align_val_t(m_table->boost_context_alignment));

			m_context = nullptr;
			m_table = nullptr;
		}

		void* m_context = nullptr;
		const joblet_dispatch_table_t* m_table = nullptr;

		friend class joblet_dispatch_tree_t;
	};

	inline void joblet_dispatch_tree_t::add(joblet_dispatch_thread_context_t& context, joblet_t& joblet, uint32_t priority)
	{
		m_add(m_tree, context.m_context, joblet, priority);
	}

	inline void joblet_dispatch_tree_t::add(joblet_dispatch_thread_context_t& context, joblet_t* const* joblets, uint32_t count, uint32_t priority)
	{
		m_add_batch(m_tree, context.m_context, joblets, count, priority);
	}

	inline joblet_t* joblet_dispatch_tree_t::try_remove(joblet_dispatch_thread_context_t& context)
	{
		return m_try_remove(m_tree, context.m_context);
	}

	inline joblet_t* joblet_dispatch_tree_t::try_remove(joblet_dispatch_thread_context_t& context, uint32_t priority_mask, uint64_t steal_mask)
	{
		return m_try_remove_masked(m_tree, context.m_context, priority_mask, steal_mask);
	}

	inline joblet_t* joblet_dispatch_tree_t::try_remove_final(joblet_dispatch_thread_context_t& context, uint32_t priority_mask, uint64_t steal_mask)
	{
		return m_table->try_remove_final(m_tree, context.m_context, priority_mask, steal_mask);
	}

	inline uint32_t joblet_dispatch_tree_t::boost_n(joblet_dispatch_boost_context_t& context, uint32_t num_joblets)
	{
		if (m_tree == nullptr || context.m_context == nullptr)
			return 0;

		return m_table->boost_n(m_tree, context.m_context, num_joblets);
	}
}
