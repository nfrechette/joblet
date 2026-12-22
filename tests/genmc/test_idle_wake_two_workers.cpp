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

// GenMC RC11 model check for the idle-mask protocol with two workers and a clear window.
//
// Geometry: 2 subtrees, 1 leaf per subtree, 2 entries per leaf, 1 priority, deferred clear on.
// Setup seeds two joblets in leaf 0, removes one with ctx_prod, and removes the other with ctx_t.
// That leaves a deferred work bit on subtree 0 and one cached leaf-0 slot in ctx_prod, so job J
// lands in subtree 0 and T's final try_remove opens a clear window over J. Worker W is already
// idle on subtree 1.
//
// Thread 0 (worker T) announces idle on subtree 0, runs its final try_remove, and runs the
// read-only contains() check before it sleeps.
// Thread 1 (producer + woken worker W) adds job J to subtree 0, claims an idle worker with
// preference for subtree 1 (W), and if W is claimed, runs W's wake-miss-repark sequence.
//
// Without contains() (JOBLET_GENMC_CHECK_CONTAINS=0), T can open a clear window while W wakes,
// misses J, and sleeps again; then T restores the bit and sleeps with J stranded.
// With contains() (JOBLET_GENMC_CHECK_CONTAINS=1), T sees J after its own window closes.

#include "genmc_common.h"

#ifndef JOBLET_GENMC_CHECK_CONTAINS
#define JOBLET_GENMC_CHECK_CONTAINS 1
#endif

namespace
{
	using settings_t = joblet_genmc::tiny_settings_t<
		/* defer_clear */ true,
		/* release_cache */ true,
		/* relaxed_walk */ false,
		/* idle_wake */ true,
		/* num_leaves */ 1,
		/* num_entries */ 2>;

	using tree_t = joblet::joblet_tree_t<1, settings_t>;
	using context_t = tree_t::thread_context_t;

	struct state_t
	{
		joblet_genmc::static_tree_t<tree_t, 2> storage;
		context_t* ctx_t = nullptr;
		context_t* ctx_w = nullptr;
		context_t* ctx_prod = nullptr;
		joblet_genmc::genmc_job_t seed_job;
		joblet_genmc::genmc_job_t seed_job_2;
		joblet_genmc::genmc_job_t job;
		joblet::joblet_t* removed_by_t = nullptr;
		joblet::joblet_t* removed_by_w = nullptr;
		uint32_t t_woken = 0;
		uint32_t t_stayed_awake = 0;
		uint32_t w_stayed_awake = 0;
	};

	void* worker_t_fn(void* arg)
	{
		state_t* s = static_cast<state_t*>(arg);
		s->storage.tree->announce_idle(*s->ctx_t);
		s->removed_by_t = s->storage.tree->try_remove(*s->ctx_t);
		if (s->removed_by_t != nullptr)
		{
			s->storage.tree->cancel_idle(*s->ctx_t);
			s->t_stayed_awake = 1;
		}
#if JOBLET_GENMC_CHECK_CONTAINS
		else if (s->storage.tree->contains())
		{
			s->storage.tree->cancel_idle(*s->ctx_t);
			s->t_stayed_awake = 1;
		}
#endif
		return nullptr;
	}

	void* producer_and_w_fn(void* arg)
	{
		state_t* s = static_cast<state_t*>(arg);
		const joblet::joblet_idle_mask_t idle_mask = s->storage.tree->add(*s->ctx_prod, s->job, 0);
		const uint32_t claimed = idle_mask != 0
			? s->storage.tree->claim_idle_worker(idle_mask, 1ULL << 1)
			: tree_t::k_no_idle_worker;

		if (claimed == 0)
		{
			s->t_woken = 1;
		}
		else if (claimed == 1)
		{
			// Worker W wakes on subtree 1, runs its removal loop, and tries to park again.
			s->removed_by_w = s->storage.tree->try_remove(*s->ctx_w);
			if (s->removed_by_w != nullptr)
			{
				s->w_stayed_awake = 1;
			}
			else
			{
				s->storage.tree->announce_idle(*s->ctx_w);
				s->removed_by_w = s->storage.tree->try_remove(*s->ctx_w);
				if (s->removed_by_w != nullptr)
				{
					s->storage.tree->cancel_idle(*s->ctx_w);
					s->w_stayed_awake = 1;
				}
#if JOBLET_GENMC_CHECK_CONTAINS
				else if (s->storage.tree->contains())
				{
					s->storage.tree->cancel_idle(*s->ctx_w);
					s->w_stayed_awake = 1;
				}
#endif
			}
		}

		return nullptr;
	}

	state_t g_state;
}

int main()
{
	g_state.storage.init();

	context_t ctx_t;
	context_t ctx_w;
	context_t ctx_prod;
	assert(ctx_t.initialize(*g_state.storage.tree, 0));
	assert(ctx_w.initialize(*g_state.storage.tree, 1));
	assert(ctx_prod.initialize(*g_state.storage.tree, 0));

	g_state.ctx_t = &ctx_t;
	g_state.ctx_w = &ctx_w;
	g_state.ctx_prod = &ctx_prod;
	g_state.seed_job.id = 0U;
	g_state.seed_job_2.id = 1U;
	g_state.job.id = 0U;

	// Seed two joblets in leaf 0, remove one with ctx_prod so it keeps a leaf-0 slot in its
	// release cache, and remove the other with ctx_t so deferred clear leaves a stale bit on
	// subtree 0.
	(void)g_state.storage.tree->add(ctx_t, g_state.seed_job, 0U);
	(void)g_state.storage.tree->add(ctx_t, g_state.seed_job_2, 0U);
	const joblet::joblet_t* removed_seed_prod = g_state.storage.tree->try_remove(ctx_prod);
	const joblet::joblet_t* removed_seed_t = g_state.storage.tree->try_remove(ctx_t);
	assert(removed_seed_prod != nullptr);
	assert(removed_seed_t != nullptr);
	assert(removed_seed_prod != removed_seed_t);
	(void)removed_seed_prod;
	(void)removed_seed_t;

	// Worker W is already asleep on subtree 1.
	g_state.storage.tree->announce_idle(ctx_w);

	pthread_t t0;
	pthread_t t1;
	assert(pthread_create(&t0, nullptr, worker_t_fn, &g_state) == 0);
	assert(pthread_create(&t1, nullptr, producer_and_w_fn, &g_state) == 0);
	assert(pthread_join(t0, nullptr) == 0);
	assert(pthread_join(t1, nullptr) == 0);

	// Both workers cannot sleep with J still in the tree.
	const bool job_taken = (g_state.removed_by_t == &g_state.job) || (g_state.removed_by_w == &g_state.job);
	const bool worker_awake = (g_state.t_woken != 0) || (g_state.t_stayed_awake != 0) || (g_state.w_stayed_awake != 0);
	assert(job_taken || worker_awake);

	uint32_t removed_mask = 0;
	joblet_genmc::record_removed(g_state.removed_by_t, removed_mask);
	joblet_genmc::record_removed(g_state.removed_by_w, removed_mask);

	ctx_prod.flush();
	joblet_genmc::verify_quiescent_and_refill(
		*g_state.storage.tree, ctx_t, ctx_w, 0x1U, removed_mask, g_state.storage.k_capacity);

	g_state.storage.shutdown();
	return 0;
}
