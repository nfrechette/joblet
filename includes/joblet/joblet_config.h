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
/// Compile-time configuration macros that control how Joblet handles asserts.
///
/// Asserts are fatal. A failed assert must terminate or unwind execution; if
/// execution continues, behavior is undefined. Every translation unit that links
/// together must use the same assert mode because `JOBLET_HAS_ASSERT_CHECKS`
/// changes internal debug fields in `joblet_tree_t`, `joblet_thread_context_t`,
/// and `joblet_boost_context_t`.
///
/// Four behaviors are supported:
/// - **Abort:** Define `JOBLET_ON_ASSERT_ABORT` to print the message to `stderr`
///   and call `std::abort()`.
/// - **Throw:** Define `JOBLET_ON_ASSERT_THROW` to throw `joblet::runtime_assert`
///   (derived from `std::runtime_error`).
/// - **Custom:** Define `JOBLET_ON_ASSERT_CUSTOM` to the name of a handler with
///   signature `void handler(const char* expression, int line, const char* file, const char* format, ...)`.
///   You can also define both `JOBLET_ON_ASSERT_CUSTOM` and your own
///   `JOBLET_ASSERT(expression, format, ...)` macro.
/// - **Disabled (default):** Define none of the macros above to remove all assert
///   checks at compile time.

// Uncomment one of these or pass it on the compiler command line:
//#define JOBLET_ON_ASSERT_ABORT
//#define JOBLET_ON_ASSERT_THROW
//#define JOBLET_ON_ASSERT_CUSTOM(expression, line, file, format, ...) (void)expression

/// Format specifier for ANSI string arguments (`const char*`) in assert format strings.
///
/// Override this macro before you include Joblet headers if your custom assert
/// handler expects a different specifier for `const char*` arguments (for example
/// `%hs` on MSVC with wide format strings).
#if !defined(JOBLET_ASSERT_STRING_FORMAT_SPECIFIER)
	#define JOBLET_ASSERT_STRING_FORMAT_SPECIFIER "%s"
#endif
