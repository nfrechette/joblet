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

#include "joblet/joblet_tree_settings.h"
#include "joblet/joblet_utils.h"

#include <cstdint>

namespace joblet
{
	/// This class holds the state that a heartbeat thread passes to joblet_tree_t::boost_n.
	/// Its template parameters match the target tree, so the compiler rejects a mismatch
	/// in priority count or settings.
	///
	/// joblet_tree_t uses strict priority order. While high-priority joblets wait, workers
	/// do not take lower-priority joblets. A heartbeat thread calls boost_n to raise
	/// lower-priority joblets by one priority and bound their wait. The caller chooses how
	/// often to boost and how many joblets to raise.
	///
	/// ```cpp
	/// void heartbeat_main(joblet_tree_t<4>& tree)
	/// {
	///     joblet_boost_context_t<4> context(tree);
	///
	///     while (running)
	///     {
	///         tree.boost_n(context, 8);
	///         std::this_thread::sleep_for(std::chrono::milliseconds(1));
	///     }
	/// }
	/// ```
	///
	/// Unlike joblet_thread_context_t, this class does not own a subtree or cache free
	/// entries. A heartbeat thread does not add or remove joblets.
	///
	/// The tree does not record joblet age, so boost_n cannot select the oldest joblet.
	/// Instead, this context tracks the next start position and spill-list turn for each
	/// priority. Each call starts past the previous stop to spread boosts across the tree.
	///
	/// Give each heartbeat thread its own context. Do not share a context across threads.
	/// Use a context only with the tree it binds to, and only while that tree exists.
	template<uint32_t num_priorities, class settings_t>
	class joblet_boost_context_t
	{
		// Match the requires clause on joblet_tree_t::boost_n.
		// A tree with fewer priorities has no boost_n, so a context for it has no use.
		static_assert(num_priorities > joblet_impl::k_first_boosted_priority,
			"a tree of one or two priorities has nothing to raise and no boost_n, see joblet_tree_t::boost_n");
		static_assert(joblet_impl::tree_settings<settings_t>, "settings_t is not valid, see joblet_impl::tree_settings");

	public:
		/// Constructs an unbound context that boost_n rejects.
		/// Call initialize before you pass this context to boost_n.
		joblet_boost_context_t() = default;

		/// Constructs a context and calls initialize on tree.
		/// Check is_valid after construction because a constructor cannot return a failure status.
		explicit joblet_boost_context_t(joblet_tree_t<num_priorities, settings_t>& tree);

		joblet_boost_context_t(const joblet_boost_context_t&) = delete;
		joblet_boost_context_t& operator=(const joblet_boost_context_t&) = delete;

		/// Binds this context to tree and resets all cursors and spill-list counters.
		/// Call this function after you construct tree.
		/// A repeat call drops any previous binding, even if the new tree has no subtrees.
		/// Returns true if the context is valid, or false if tree has no subtrees.
		bool initialize(joblet_tree_t<num_priorities, settings_t>& tree);

		/// Returns true if this context holds a binding to a valid tree.
		bool is_valid() const { return m_tree != nullptr; }

	private:
		// The target tree, or nullptr when this context holds no binding.
		joblet_tree_t<num_priorities, settings_t>* m_tree = nullptr;

		// Next flat entry index for each priority's resident boost scan.
		// boost_n scans entries in index order from here and wraps once at the end of the tree.
		// After a boost, boost_n sets this cursor to one past the last entry it moves.
		// A stale index is safe because the cursor only sets the start position.
		uint32_t m_cursor[num_priorities] = {};

		// Next subtree index for each priority's spill-list boost scan.
		// This cursor stays separate from m_cursor because a priority with only spilled
		// joblets does not move m_cursor. Without it, every boost starts at the same subtree.
		uint32_t m_spill_cursor[num_priorities] = {};

		// Boost count per priority toward the next spill-first turn.
		// When a count reaches settings_t::k_boost_spilled_first_period, boost_n scans
		// spill lists before resident entries and resets the count.
		// Without this turn, steady resident work can keep spilled joblets from every boost.
		uint32_t m_num_boosts_since_spilled_first[num_priorities] = {};

#if defined(JOBLET_HAS_ASSERT_CHECKS)
		// Generation ID of m_tree, or 0 when m_tree is nullptr.
		// boost_n checks this ID to detect a new tree built at the address of an old tree.
		uint64_t m_tree_generation = 0;
#endif

		friend class joblet_tree_t<num_priorities, settings_t>;
	};
}

// Member functions live in joblet_boost_context.impl.h and need the full joblet_tree_t definition.
// joblet_tree.h includes this header first and includes all impl headers after joblet_tree_t.
// Include joblet_tree.h here so both headers compile in that order regardless of include order.
#include "joblet/joblet_tree.h"
