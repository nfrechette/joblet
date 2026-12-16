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

// This translation unit emits a standalone object for the 4-priority tree with k_topology set to
// single_subtree. That topology removes the root level and changes every hot path, so the default
// object does not cover it.
//
// This file stays separate from joblet_codegen.cpp so the default tree object stays unchanged.
// cmake/check_codegen_tail_calls.cmake inspects this object to verify that the hot functions stay
// frameless and end in tail jumps.

#include "joblet/joblet_tree.h"

namespace joblet_codegen
{
	// Use a named namespace so the tree functions keep external linkage and stay in the object.
	struct single_subtree_settings_t : joblet::joblet_tree_settings_t
	{
		static constexpr joblet::joblet_tree_topology_t k_topology = joblet::joblet_tree_topology_t::single_subtree;
	};
}

namespace joblet
{
	template class joblet_tree_t<4, joblet_codegen::single_subtree_settings_t>;
	template class joblet_thread_context_t<4, joblet_codegen::single_subtree_settings_t>;
	template class joblet_boost_context_t<4, joblet_codegen::single_subtree_settings_t>;
}
