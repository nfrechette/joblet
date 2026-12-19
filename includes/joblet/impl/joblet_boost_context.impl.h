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

#include <cstdint>

namespace joblet
{
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE joblet_boost_context_t<num_priorities, settings_t>::joblet_boost_context_t(joblet_tree_t<num_priorities, settings_t>& tree)
	{
		initialize(tree);
	}

	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE bool joblet_boost_context_t<num_priorities, settings_t>::initialize(joblet_tree_t<num_priorities, settings_t>& tree)
	{
		// Reset state first so a failed call leaves this context invalid and clears any old tree pointer
		m_tree = nullptr;
#if defined(JOBLET_HAS_ASSERT_CHECKS)
		m_tree_generation = 0;
#endif

		for (uint32_t priority = 0; priority < num_priorities; ++priority)
		{
			m_cursor[priority] = 0;
			m_spill_cursor[priority] = 0;
			m_num_boosts_since_spilled_first[priority] = 0;
		}

		// Refuse an invalid tree so is_valid reports that this context cannot boost work
		if (!tree.is_valid()) [[unlikely]]
			return false;

		// Cursors start at 0 because a single heartbeat thread usually drives boost_n
		m_tree = &tree;
#if defined(JOBLET_HAS_ASSERT_CHECKS)
		m_tree_generation = tree.m_generation;
#endif

		return true;
	}
}
