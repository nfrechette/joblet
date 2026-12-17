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

#include <cstdint>

namespace joblet
{
	/// Optional priority names for a 4-priority tree.
	///
	/// joblet_tree_t accepts any priority count and takes a uint32_t priority on every call,
	/// so this enum is not part of the tree API. Cast a value to uint32_t before you pass it:
	///
	/// ```cpp
	/// tree.add(context, joblet, uint32_t(joblet_priority_t::high));
	/// ```
	///
	/// Lower values have higher priority: workers drain realtime (0) before high (1),
	/// normal (2), and low (3). Define your own enum for a tree with a different priority count.
	enum class joblet_priority_t : uint8_t
	{
		realtime	= 0,	///< Highest priority (0); never skipped by starved removal or raised into by boost_n.
		high		= 1,	///< High priority (1).
		normal		= 2,	///< Normal priority (2).
		low			= 3,	///< Lowest priority (3).
	};
}
