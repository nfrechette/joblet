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

// GenMC RC11 model check for deferred leaf clear (k_defer_cached_leaf_clear = true).
//
// Geometry: 2 subtrees, 2 leaves per subtree, 2 entries per leaf, 2 priorities.
// Thread 0 removes its only priority-0 joblet, which defers the subtree and root clear because leaf
// 0 stays in its add cache and subtree 0 holds no lower-priority work. Thread 0 then adds a new
// priority-0 joblet while Thread 1 steals, observes the stale bit, and clears the masks. Neither
// priority may strand a joblet.

#include "genmc_common.h"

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

	struct state_t
	{
		joblet_genmc::static_tree_t<tree_t, 2> storage;
		context_t* ctx0 = nullptr;
		context_t* ctx1 = nullptr;
		joblet_genmc::genmc_job_t jobs[3];
		joblet::joblet_t* removed_by_t0 = nullptr;
		joblet::joblet_t* removed_by_t1 = nullptr;
	};

	void* owner_fn(void* arg)
	{
		state_t* s = static_cast<state_t*>(arg);
		s->removed_by_t0 = s->storage.tree->try_remove(*s->ctx0);
		s->storage.tree->add(*s->ctx0, s->jobs[2], 0);
		return nullptr;
	}

	void* thief_fn(void* arg)
	{
		state_t* s = static_cast<state_t*>(arg);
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

	for (uint32_t i = 0; i < 3; ++i)
		g_state.jobs[i].id = i;

	// Seed job 0 at priority 0 in subtree 0 (ctx0 caches leaf 0) and job 1 at priority 1 in subtree 1.
	g_state.storage.tree->add(ctx0, g_state.jobs[0], 0);
	g_state.storage.tree->add(ctx1, g_state.jobs[1], 1);

	pthread_t t0;
	pthread_t t1;
	assert(pthread_create(&t0, nullptr, owner_fn, &g_state) == 0);
	assert(pthread_create(&t1, nullptr, thief_fn, &g_state) == 0);
	assert(pthread_join(t0, nullptr) == 0);
	assert(pthread_join(t1, nullptr) == 0);

	uint32_t removed_mask = 0;
	joblet_genmc::record_removed(g_state.removed_by_t0, removed_mask);
	joblet_genmc::record_removed(g_state.removed_by_t1, removed_mask);

	joblet_genmc::verify_quiescent_and_refill(
		*g_state.storage.tree, ctx1, ctx0, 0x7U, removed_mask, g_state.storage.k_capacity);

	g_state.storage.shutdown();
	return 0;
}
