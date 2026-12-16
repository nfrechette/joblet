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

// GenMC RC11 model check for the built-in k_idle_wake wakeup guarantee.
//
// Geometry: 2 subtrees, 2 leaves per subtree, 2 entries per leaf, 2 priorities.
// Thread 0 adds a priority-1 joblet to subtree 0 and claims any idle worker from the returned mask.
// Thread 1 announces idle on subtree 1, calls try_remove once more, and cancels idle if it takes
// work. Under RC11, either Thread 1 takes the joblet or Thread 0 claims subtree 1 to wake it. This
// test runs with both acquire and relaxed priority walks.

#include "genmc_common.h"

#ifndef JOBLET_GENMC_RELAXED_WALK
#define JOBLET_GENMC_RELAXED_WALK 0
#endif

namespace
{
	using settings_t = joblet_genmc::tiny_settings_t<
		/* defer_clear */ true,
		/* release_cache */ true,
		/* relaxed_walk */ JOBLET_GENMC_RELAXED_WALK != 0,
		/* idle_wake */ true,
		/* num_leaves */ 2,
		/* num_entries */ 2>;

	using tree_t = joblet::joblet_tree_t<2, settings_t>;
	using context_t = tree_t::thread_context_t;

	struct state_t
	{
		joblet_genmc::static_tree_t<tree_t, 2> storage;
		context_t* ctx0 = nullptr;
		context_t* ctx1 = nullptr;
		joblet_genmc::genmc_job_t job;
		joblet::joblet_t* removed_by_t1 = nullptr;
		uint32_t woke_worker = 0;
	};

	void* producer_fn(void* arg)
	{
		state_t* s = static_cast<state_t*>(arg);
		const joblet::joblet_idle_mask_t idle_mask = s->storage.tree->add(*s->ctx0, s->job, 1);
		if (idle_mask != 0 && s->storage.tree->claim_idle_worker(idle_mask) != tree_t::k_no_idle_worker)
			s->woke_worker = 1;

		return nullptr;
	}

	void* worker_fn(void* arg)
	{
		state_t* s = static_cast<state_t*>(arg);
		s->storage.tree->announce_idle(*s->ctx1);
		s->removed_by_t1 = s->storage.tree->try_remove(*s->ctx1);
		if (s->removed_by_t1 != nullptr)
			s->storage.tree->cancel_idle(*s->ctx1);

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
	g_state.job.id = 0;

	pthread_t t0;
	pthread_t t1;
	assert(pthread_create(&t0, nullptr, producer_fn, &g_state) == 0);
	assert(pthread_create(&t1, nullptr, worker_fn, &g_state) == 0);
	assert(pthread_join(t0, nullptr) == 0);
	assert(pthread_join(t1, nullptr) == 0);

	// Either the worker took the joblet or the producer claimed subtree 1 to wake it.
	assert(g_state.removed_by_t1 == &g_state.job || g_state.woke_worker != 0);

	uint32_t removed_mask = 0;
	joblet_genmc::record_removed(g_state.removed_by_t1, removed_mask);

	joblet_genmc::verify_quiescent_and_refill(
		*g_state.storage.tree, ctx1, ctx0, 0x1U, removed_mask, g_state.storage.k_capacity);

	g_state.storage.shutdown();
	return 0;
}
