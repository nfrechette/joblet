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

#include "catch2.impl.h"
#include "test_utils.h"

using namespace joblet;
using namespace joblet_test;

#if defined(JOBLET_ON_ASSERT_ABORT)

TEST_CASE("JOBLET_ON_ASSERT_ABORT enables assert checks", "[joblet_assert][unit]")
{
#if !defined(JOBLET_HAS_ASSERT_CHECKS)
	FAIL("JOBLET_HAS_ASSERT_CHECKS must be defined when JOBLET_ON_ASSERT_ABORT is set");
#endif

	JOBLET_ASSERT(true, "passing assert does not abort");

#if JOBLET_TEST_CAN_FORK
	CHECK(terminates_with_trap([]()
	{
		JOBLET_ASSERT(false, "formatted " JOBLET_ASSERT_STRING_FORMAT_SPECIFIER " %d", "value", 42);
	}));

	CHECK(terminates_with_trap([]()
	{
		joblet_t joblet;
		(void)make_joblet_ptr(joblet, k_joblet_max_tag + 1);
	}));

	CHECK(terminates_with_trap([]()
	{
		tree_t tree(1);
		thread_context_t context(tree);
		joblet_t joblet;
		tree.add(context, joblet, (uint32_t)joblet_priority_t::normal);
		tree.add(context, joblet, (uint32_t)joblet_priority_t::normal);
	}));
#endif
}

#endif
