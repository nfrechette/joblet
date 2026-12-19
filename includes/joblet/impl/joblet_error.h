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

#include "joblet/joblet_config.h"

// See joblet/joblet_config.h for how to configure assert behavior.

#if defined(JOBLET_ON_ASSERT_ABORT)

	#include <cstdarg>
	#include <cstdio>
	#include <cstdlib>

	namespace joblet
	{
		namespace joblet_impl
		{
			[[noreturn]] inline void on_assert_abort(const char* expression, int line, const char* file, const char* format, ...)
			{
				(void)expression;
				(void)line;
				(void)file;

				va_list args;
				va_start(args, format);

				std::vfprintf(stderr, format, args);
				std::fprintf(stderr, "\n");

				va_end(args);

				std::abort();
			}
		}
	}

	#if defined(_MSC_VER) && !defined(__clang__) && (!defined(_MSVC_TRADITIONAL) || _MSVC_TRADITIONAL)
		#define JOBLET_ASSERT(expression, format, ...) do { if (!(expression)) ::joblet::joblet_impl::on_assert_abort(#expression, __LINE__, __FILE__, (format), ## __VA_ARGS__); } while (false)
	#else
		#define JOBLET_ASSERT(expression, format, ...) do { if (!(expression)) ::joblet::joblet_impl::on_assert_abort(#expression, __LINE__, __FILE__, (format) __VA_OPT__(,) __VA_ARGS__); } while (false)
	#endif
	#define JOBLET_HAS_ASSERT_CHECKS
	#define JOBLET_NO_EXCEPT noexcept

#elif defined(JOBLET_ON_ASSERT_THROW)

	#include <cstdarg>
	#include <cstdio>
	#include <stdexcept>
	#include <string>

	namespace joblet
	{
		/// Exception thrown on a failed assert when JOBLET_ON_ASSERT_THROW is defined.
		class runtime_assert final : public std::runtime_error
		{
		public:
			runtime_assert() = delete;

			using std::runtime_error::runtime_error;
		};

		namespace joblet_impl
		{
			[[noreturn]] inline void on_assert_throw(const char* expression, int line, const char* file, const char* format, ...)
			{
				(void)expression;
				(void)line;
				(void)file;

				constexpr int k_buffer_size = 1 * 1024;
				char buffer[k_buffer_size];

				va_list args;
				va_start(args, format);

				const int count = std::vsnprintf(buffer, k_buffer_size, format, args);

				va_end(args);

				if (count >= 0 && count < k_buffer_size)
					throw runtime_assert(std::string(&buffer[0], static_cast<std::string::size_type>(count)));
				else
					throw runtime_assert("Failed to format assert message!\n");
			}
		}
	}

	#if defined(_MSC_VER) && !defined(__clang__) && (!defined(_MSVC_TRADITIONAL) || _MSVC_TRADITIONAL)
		#define JOBLET_ASSERT(expression, format, ...) do { if (!(expression)) ::joblet::joblet_impl::on_assert_throw(#expression, __LINE__, __FILE__, (format), ## __VA_ARGS__); } while (false)
	#else
		#define JOBLET_ASSERT(expression, format, ...) do { if (!(expression)) ::joblet::joblet_impl::on_assert_throw(#expression, __LINE__, __FILE__, (format) __VA_OPT__(,) __VA_ARGS__); } while (false)
	#endif
	#define JOBLET_HAS_ASSERT_CHECKS
	#define JOBLET_NO_EXCEPT

#elif defined(JOBLET_ON_ASSERT_CUSTOM)

	#if !defined(JOBLET_ASSERT)
		#if defined(_MSC_VER) && !defined(__clang__) && (!defined(_MSVC_TRADITIONAL) || _MSVC_TRADITIONAL)
			#define JOBLET_ASSERT(expression, format, ...) do { if (!(expression)) JOBLET_ON_ASSERT_CUSTOM(#expression, __LINE__, __FILE__, (format), ## __VA_ARGS__); } while (false)
		#else
			#define JOBLET_ASSERT(expression, format, ...) do { if (!(expression)) JOBLET_ON_ASSERT_CUSTOM(#expression, __LINE__, __FILE__, (format) __VA_OPT__(,) __VA_ARGS__); } while (false)
		#endif
	#endif

	#define JOBLET_HAS_ASSERT_CHECKS
	#define JOBLET_NO_EXCEPT

#else

	#define JOBLET_ASSERT(expression, format, ...) ((void)0)
	#define JOBLET_NO_EXCEPT noexcept

#endif
