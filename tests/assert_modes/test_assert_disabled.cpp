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

#include <joblet/joblet_tree.h>

#if defined(JOBLET_HAS_ASSERT_CHECKS)
	#error "JOBLET_HAS_ASSERT_CHECKS must not be defined when no JOBLET_ON_ASSERT_* macro is set"
#endif

namespace
{
	struct starved_settings_t : joblet::joblet_tree_settings_t
	{
		static constexpr uint32_t k_starved_removal_period = 8;
	};

	using default_context_t = joblet::joblet_tree_t<4>::thread_context_t;
	using starved_context_t = joblet::joblet_tree_t<4, starved_settings_t>::thread_context_t;

	// With asserts disabled, starved removal state adds no size to the thread context.
	static_assert(sizeof(starved_context_t) == sizeof(default_context_t));
}

int main()
{
	int side_effect = 0;
	JOBLET_ASSERT((++side_effect, false), "stripped assert must not evaluate its expression");
	if (side_effect != 0)
		return 1;

	joblet::joblet_tree_t<4> tree(1);
	joblet::joblet_thread_context_t<4> context(tree);
	if (!context.is_valid())
		return 2;

	joblet::joblet_t joblet;
	tree.add(context, joblet, 0);
	if (tree.try_remove(context) != &joblet)
		return 3;

	context.flush();
	return 0;
}
