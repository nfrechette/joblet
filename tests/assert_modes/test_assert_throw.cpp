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

#include <string>

#if !defined(JOBLET_HAS_ASSERT_CHECKS)
	#error "JOBLET_HAS_ASSERT_CHECKS must be defined when JOBLET_ON_ASSERT_THROW is set"
#endif

int main()
{
	JOBLET_ASSERT(true, "passing assert must not throw");

	bool caught_plain = false;
	try
	{
		JOBLET_ASSERT(false, "plain assert message");
	}
	catch (const joblet::runtime_assert& ex)
	{
		caught_plain = (std::string(ex.what()) == "plain assert message");
	}
	if (!caught_plain)
		return 1;

	bool caught_formatted = false;
	try
	{
		JOBLET_ASSERT(false, "formatted " JOBLET_ASSERT_STRING_FORMAT_SPECIFIER " %d", "value", 42);
	}
	catch (const joblet::runtime_assert& ex)
	{
		caught_formatted = (std::string(ex.what()) == "formatted value 42");
	}
	if (!caught_formatted)
		return 2;

	joblet::joblet_t joblet;
	bool caught_tag = false;
	try
	{
		(void)joblet::make_joblet_ptr(joblet, joblet::k_joblet_max_tag + 1);
	}
	catch (const joblet::runtime_assert& ex)
	{
		caught_tag = (std::string(ex.what()) == "a tag holds three bits");
	}
	if (!caught_tag)
		return 3;

	joblet::joblet_tree_t<4> tree(1);
	joblet::joblet_thread_context_t<4> context(tree);
	if (!context.is_valid())
		return 4;

	tree.add(context, joblet, 0);

	bool caught_double_add = false;
	try
	{
		tree.add(context, joblet, 0);
	}
	catch (const joblet::runtime_assert&)
	{
		caught_double_add = true;
	}
	if (!caught_double_add)
		return 5;

	joblet::joblet_thread_context_t<4> unbound_context;
	bool caught_unbound_add = false;
	try
	{
		tree.add(unbound_context, joblet, 0);
	}
	catch (const joblet::runtime_assert&)
	{
		caught_unbound_add = true;
	}
	if (!caught_unbound_add)
		return 6;

	bool caught_unbound_remove = false;
	try
	{
		(void)tree.try_remove(unbound_context);
	}
	catch (const joblet::runtime_assert&)
	{
		caught_unbound_remove = true;
	}
	if (!caught_unbound_remove)
		return 7;

	if (tree.try_remove(context) != &joblet)
		return 8;

	context.flush();
	return 0;
}
