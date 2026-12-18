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

// GenMC RC11 model check for masked try_remove under an external event count with deferred leaf
// clear (k_defer_cached_leaf_clear = true).
//
// Geometry: 2 subtrees (or 1 for single_subtree), 2 leaves per subtree, 2 entries per leaf,
// 2 priorities. Before the concurrent phase, ctx1 adds and removes a priority-0 joblet so deferred
// clear leaves a stale priority-0 bit in ctx1's subtree. Thread 0 adds a priority-1 joblet to ctx0,
// executes a seq_cst fence, and loads the waiter count. Thread 1 announces with seq_cst, executes a
// seq_cst fence, and retries masked try_remove up to popcount(priority_mask) + 1 times. Under RC11,
// either Thread 1 removes the priority-1 joblet or Thread 0 observes the waiter and wakes it.

#include "genmc_common.h"

#include <atomic>

namespace
{
	using settings_t = joblet_genmc::tiny_settings_t<
		/* defer_clear */ true,
		/* release_cache */ true,
		/* relaxed_walk */ false,
		/* idle_wake */ false,
		/* num_leaves */ 2,
		/* num_entries */ 2>;

	using tree_t = joblet::joblet_tree_t<2, settings_t>;
	using context_t = tree_t::thread_context_t;

	constexpr uint32_t k_priority_mask = 0x3U;
	constexpr uint32_t k_max_masked_attempts = 3;	// popcount(k_priority_mask) + 1

	struct state_t
	{
		joblet_genmc::static_tree_t<tree_t, 2> storage;
		context_t* ctx0 = nullptr;
		context_t* ctx1 = nullptr;
		joblet_genmc::genmc_job_t jobs[2];
		std::atomic<uint32_t> num_waiters{ 0 };
		joblet::joblet_t* removed_by_t1 = nullptr;
		uint32_t woke_worker = 0;
	};

	void* producer_fn(void* arg)
	{
		state_t* s = static_cast<state_t*>(arg);
		s->storage.tree->add(*s->ctx0, s->jobs[1], 1);

		// Matches class_event_count_t::notify_after_add in test_joblet_tree_park.cpp.
		std::atomic_thread_fence(std::memory_order_seq_cst);
		if (s->num_waiters.load(std::memory_order_relaxed) != 0)
			s->woke_worker = 1;

		return nullptr;
	}

	void* worker_fn(void* arg)
	{
		state_t* s = static_cast<state_t*>(arg);

		// Matches class_event_count_t::prepare_wait in test_joblet_tree_park.cpp.
		s->num_waiters.fetch_add(1, std::memory_order_seq_cst);
		std::atomic_thread_fence(std::memory_order_seq_cst);

		for (uint32_t attempt = 0; attempt < k_max_masked_attempts; ++attempt)
		{
			s->removed_by_t1 = s->storage.tree->try_remove(*s->ctx1, k_priority_mask);
			if (s->removed_by_t1 != nullptr)
				break;
		}

		return nullptr;
	}

	state_t g_state;
}

int main()
{
	g_state.storage.init();

	context_t ctx0;
	context_t ctx1;
	assert(ctx0.initialize(*g_state.storage.tree, 0));
	assert(ctx1.initialize(*g_state.storage.tree, 1));
	g_state.ctx0 = &ctx0;
	g_state.ctx1 = &ctx1;
	g_state.jobs[0].id = 0;
	g_state.jobs[1].id = 1;

	// Add and remove job 0 in ctx1's cached leaf so deferred clear leaves a stale priority-0 bit.
	g_state.storage.tree->add(ctx1, g_state.jobs[0], 0);
	const joblet::joblet_t* seeded = g_state.storage.tree->try_remove(ctx1, k_priority_mask);
	assert(seeded == &g_state.jobs[0]);
	(void)seeded;

	pthread_t t0;
	pthread_t t1;
	assert(pthread_create(&t0, nullptr, producer_fn, &g_state) == 0);
	assert(pthread_create(&t1, nullptr, worker_fn, &g_state) == 0);
	assert(pthread_join(t0, nullptr) == 0);
	assert(pthread_join(t1, nullptr) == 0);

	// Either the masked worker took the joblet or the producer saw the waiter and woke it.
	assert(g_state.removed_by_t1 == &g_state.jobs[1] || g_state.woke_worker != 0);

	uint32_t removed_mask = 0;
	joblet_genmc::record_removed(g_state.removed_by_t1, removed_mask);

	joblet_genmc::verify_quiescent_and_refill(
		*g_state.storage.tree, ctx1, ctx0, 0x2U, removed_mask, g_state.storage.k_capacity);

	g_state.storage.shutdown();
	return 0;
}
