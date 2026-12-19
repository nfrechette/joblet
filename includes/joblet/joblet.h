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

#include "joblet/impl/joblet_error.h"

#include <atomic>
#include <cstdint>

namespace joblet
{
	/// Base or intrusive member for a work item submitted to a joblet_tree_t.
	///
	/// This class stores no payload and no dispatch callback so every job stays as small as
	/// possible. Inherit from joblet_t or embed it as a member, then cast back or apply the
	/// member offset in your removal loop and invoke your work directly, via function pointer,
	/// or via virtual dispatch:
	///
	/// ```cpp
	/// struct my_job_t : joblet_t
	/// {
	///     using dispatch_t = void (*)(my_job_t*);
	///     dispatch_t dispatch_fun = nullptr;
	/// };
	///
	/// while (joblet_t* joblet = tree.try_remove(context))
	/// {
	///     my_job_t* job = static_cast<my_job_t*>(joblet);
	///     job->dispatch_fun(job);
	/// }
	/// ```
	class joblet_t
	{
	public:
		/// Constructs an unscheduled joblet.
		joblet_t() = default;

		// Non-copyable and non-movable because a joblet in a tree must keep a stable address.
		joblet_t(const joblet_t&) = delete;
		joblet_t& operator=(const joblet_t&) = delete;

	private:
		// Bit 0 tracks whether this joblet is in a tree (asserted in debug builds only).
		// Callers must not add the same joblet twice before a removal returns it.
		static constexpr uintptr_t k_joblet_not_added = 0;
		static constexpr uintptr_t k_joblet_added = 1;

		// Masks off bit 0 to extract the next spilled joblet pointer from m_state.
		// A non-spilled joblet holds k_joblet_added (debug) and masks to nullptr, just like
		// the tail of a spill list.
		static constexpr uintptr_t k_joblet_spill_next_mask = ~k_joblet_added;

		// Tail sentinel for spill lists when k_joblet_tags is true.
		// Bits 0 to 2 hold the tag, so a null successor with tag 0 would look like k_joblet_not_added.
		// Address 8 is never a valid joblet pointer (see docs/details/joblet_tags.md).
		static constexpr uintptr_t k_joblet_tagged_spill_end = 8;

		// Intrusive state word: 0 when outside a tree, 1 when resident in a tree (debug), or
		// the next spilled joblet pointer in bits 1+ with bit 0 set.
		// When k_joblet_tags is true, bits 0 to 2 hold the 3-bit tag while spilled.
		std::atomic<uintptr_t> m_state{k_joblet_not_added};

		// Any joblet_tree_t instantiation can access m_state; joblet_t stays non-templated.
		template<uint32_t num_priorities, class settings_t>
		friend class joblet_tree_t;
	};

	// Alignment >= 2 guarantees bit 0 of every joblet_t* address is 0.
	static_assert(alignof(joblet_t) >= 2, "joblet_t must be aligned enough to leave bit 0 of m_state free");

	struct joblet_tagged_t;

	/// Tagged joblet pointer used by add() and try_remove() when k_joblet_tags is true.
	/// Stores a 3-bit user tag in the low pointer bits with zero extra storage in joblet_t:
	///
	/// ```cpp
	/// tree.add(context, make_joblet_ptr(job, k_kind_render), priority);
	///
	/// while (joblet_ptr_t joblet = tree.try_remove(context))
	///     dispatch_by_kind(get_joblet_tag(joblet), get_joblet(joblet));
	/// ```
	///
	/// Defined as a pointer to an incomplete type rather than a class so every ABI returns it
	/// in a register (a class return value on Microsoft x64 passes through memory and breaks
	/// try_remove() tail calls). The incomplete type prevents accidental dereference, converts
	/// to bool, and uses nullptr for an empty removal.
	using joblet_ptr_t = joblet_tagged_t*;

	/// Bit width of a joblet tag.
	static constexpr uint32_t k_joblet_num_tag_bits = 3;

	/// Maximum value of a joblet tag.
	static constexpr uint32_t k_joblet_max_tag = (1U << k_joblet_num_tag_bits) - 1;

	/// Packs joblet's address with a 3-bit tag (must be <= k_joblet_max_tag; no default tag).
	inline joblet_ptr_t make_joblet_ptr(joblet_t& joblet, uint32_t tag)
	{
		JOBLET_ASSERT(tag <= k_joblet_max_tag, "a tag holds three bits");
		return reinterpret_cast<joblet_ptr_t>(reinterpret_cast<uintptr_t>(&joblet) | tag);
	}

	/// Extracts the untagged joblet_t* address from a joblet_ptr_t.
	inline joblet_t* get_joblet(joblet_ptr_t joblet)
	{
		return reinterpret_cast<joblet_t*>(reinterpret_cast<uintptr_t>(joblet) & ~uintptr_t(k_joblet_max_tag));
	}

	/// Extracts the 3-bit tag from a joblet_ptr_t.
	inline uint32_t get_joblet_tag(joblet_ptr_t joblet)
	{
		return uint32_t(reinterpret_cast<uintptr_t>(joblet) & k_joblet_max_tag);
	}
}
