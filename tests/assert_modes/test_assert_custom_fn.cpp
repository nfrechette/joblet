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

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>

namespace
{
	struct custom_assert_error_t
	{
		std::string expression;
		int line = 0;
		std::string file;
		std::string message;
	};

	[[noreturn]] void on_custom_assert_impl(const char* expression, int line, const char* file, const char* format, ...)
	{
		char buffer[512];
		va_list args;
		va_start(args, format);
		std::vsnprintf(buffer, sizeof(buffer), format, args);
		va_end(args);

		throw custom_assert_error_t{ expression, line, file, buffer };
	}
}

#define JOBLET_ON_ASSERT_CUSTOM on_custom_assert_impl
#include <joblet/joblet_tree.h>

#if !defined(JOBLET_HAS_ASSERT_CHECKS)
	#error "JOBLET_HAS_ASSERT_CHECKS must be defined when JOBLET_ON_ASSERT_CUSTOM is set"
#endif

int main()
{
	JOBLET_ASSERT(true, "passing assert must not call custom handler");

	bool caught = false;
	try
	{
		JOBLET_ASSERT(false, "custom " JOBLET_ASSERT_STRING_FORMAT_SPECIFIER " %d", "msg", 9);
	}
	catch (const custom_assert_error_t& err)
	{
		caught = (err.expression == "false" && err.line > 0 && !err.file.empty() && err.message == "custom msg 9");
	}
	if (!caught)
		return 1;

	joblet::joblet_t joblet;
	bool caught_tag = false;
	try
	{
		(void)joblet::make_joblet_ptr(joblet, joblet::k_joblet_max_tag + 1);
	}
	catch (const custom_assert_error_t& err)
	{
		caught_tag = (err.message == "a tag holds three bits");
	}
	if (!caught_tag)
		return 2;

	return 0;
}
