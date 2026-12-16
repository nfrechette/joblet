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

// GenMC RC11 model check for the single_subtree topology.
//
// Geometry: 1 subtree, 2 leaves, 2 entries per leaf, 2 priorities. Two contexts share the subtree.
// This topology has no root level, so subtree masks sit at the top and exercise paths absent from
// multi-subtree trees.
//
// With JOBLET_GENMC_SINGLE_PARK=0, Thread 0 adds a joblet to leaf 0 while Thread 1 removes the
// prior joblet, empties the leaf, and clears the subtree mask. The subtree mask repair must not
// strand the new joblet.
//
// With JOBLET_GENMC_SINGLE_PARK=1, deferred leaf clear leaves a stale priority-0 bit over an empty
// leaf. Thread 0 adds a priority-1 joblet, fences, and checks the waiter count while Thread 1
// announces, fences, and calls try_remove. The worker must skip the stale priority-0 bit and reach
// priority 1, or Thread 0 must observe the waiter and wake it.

#include "genmc_common.h"

#include <atomic>

#ifndef JOBLET_GENMC_SINGLE_PARK
#define JOBLET_GENMC_SINGLE_PARK 0
#endif

#ifndef JOBLET_GENMC_RELAXED_WALK
#define JOBLET_GENMC_RELAXED_WALK 0
#endif

namespace
{
	using settings_t = joblet_genmc::tiny_settings_t<
		/* defer_clear */ true,
		/* release_cache */ true,
		/* relaxed_walk */ JOBLET_GENMC_RELAXED_WALK != 0,
		/* idle_wake */ false,
		/* num_leaves */ 2,
		/* num_entries */ 2,
		joblet::joblet_tree_topology_t::single_subtree>;

	using tree_t = joblet::joblet_tree_t<2, settings_t>;
	using context_t = tree_t::thread_context_t;

	static_assert(tree_t::k_max_subtrees == 1);

	struct state_t
	{
		joblet_genmc::static_tree_t<tree_t, 1> storage;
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

#if JOBLET_GENMC_SINGLE_PARK
		s->storage.tree->add(*s->ctx0, s->jobs[1], 1);

		// Matches event_count_t::notify_after_add in test_joblet_tree_park.cpp.
		std::atomic_thread_fence(std::memory_order_seq_cst);
		if (s->num_waiters.load(std::memory_order_relaxed) != 0)
			s->woke_worker = 1;
#else
		s->storage.tree->add(*s->ctx0, s->jobs[1], 0);
#endif

		return nullptr;
	}

	void* worker_fn(void* arg)
	{
		state_t* s = static_cast<state_t*>(arg);

#if JOBLET_GENMC_SINGLE_PARK
		// Matches event_count_t::prepare_wait in test_joblet_tree_park.cpp.
		s->num_waiters.fetch_add(1, std::memory_order_seq_cst);
		std::atomic_thread_fence(std::memory_order_seq_cst);
#endif

		s->removed_by_t1 = s->storage.tree->try_remove(*s->ctx1);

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

	uint32_t expected_mask = 0x3U;

#if JOBLET_GENMC_SINGLE_PARK
	// Add and remove job 0 in ctx1's cached leaf so deferred clear leaves a stale priority-0 bit.
	g_state.storage.tree->add(ctx1, g_state.jobs[0], 0);
	const joblet::joblet_t* seeded = g_state.storage.tree->try_remove(ctx1);
	assert(seeded == &g_state.jobs[0]);
	(void)seeded;

	expected_mask = 0x2U;
#else
	// Seed job 0 in leaf 0 (cached by ctx0) so Thread 0 publishes into the leaf that Thread 1 clears.
	g_state.storage.tree->add(ctx0, g_state.jobs[0], 0);
#endif

	pthread_t t0;
	pthread_t t1;
	assert(pthread_create(&t0, nullptr, producer_fn, &g_state) == 0);
	assert(pthread_create(&t1, nullptr, worker_fn, &g_state) == 0);
	assert(pthread_join(t0, nullptr) == 0);
	assert(pthread_join(t1, nullptr) == 0);

#if JOBLET_GENMC_SINGLE_PARK
	// Either the worker took the joblet or the producer saw the waiter and woke it.
	assert(g_state.removed_by_t1 == &g_state.jobs[1] || g_state.woke_worker != 0);
#endif

	uint32_t removed_mask = 0;
	joblet_genmc::record_removed(g_state.removed_by_t1, removed_mask);

	joblet_genmc::verify_quiescent_and_refill(
		*g_state.storage.tree, ctx1, ctx0, expected_mask, removed_mask, g_state.storage.k_capacity);

	g_state.storage.shutdown();
	return 0;
}
