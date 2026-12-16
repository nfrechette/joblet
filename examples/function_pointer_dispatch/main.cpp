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

// Minimal single-threaded example: dispatch work through a function pointer.
//
// joblet_tree_t schedules joblets, but it does not run them. Because joblet_t holds only one
// internal state word, the caller supplies both the payload and the dispatch mechanism. Here, job_t
// derives from joblet_t and stores a function pointer.
//
// Read this file first. vtable_dispatch, joblet_as_member, and tagged_dispatch keep this same
// structure and change only how each job is represented and invoked.

#include <joblet/joblet_tree.h>

#include <cstdint>
#include <cstdio>
#include <vector>

using namespace joblet;

// Four priorities match joblet_priority_t. Always take context and stats types from tree_t so they
// use the same template arguments.
using tree_t = joblet_tree_t<4>;
using thread_context_t = tree_t::thread_context_t;
using tree_stats_t = tree_t::tree_stats_t;

namespace
{
	// Derive from joblet_t to attach a dispatch pointer and job payload to one schedulable object.
	struct job_t : joblet_t
	{
		using dispatch_t = void (*)(job_t*);

		dispatch_t dispatch_fun = nullptr;

		uint32_t input = 0;
		uint32_t output = 0;
		bool has_run = false;
	};

	void square(job_t* job)
	{
		job->output = job->input * job->input;
		job->has_run = true;
	}
}

int main()
{
	constexpr uint32_t k_num_jobs = 1000;

	// One subtree holds 4096 entries and matches one thread, which always checks its own subtree first.
	tree_t tree(1);

	if (!tree.is_valid())
	{
		printf("failed to build the tree\n");
		return 1;
	}

	// Each thread that uses the tree needs its own context. The context caches free entries and tracks
	// the descent bias, so two threads must never share one.
	thread_context_t context;

	if (!context.initialize(tree))
	{
		printf("failed to register the thread with the tree\n");
		return 1;
	}

	// The caller owns joblet storage. Each joblet must keep a fixed address and stay alive until
	// try_remove returns it. A fixed-size vector satisfies both rules because joblet_t cannot copy or
	// move.
	std::vector<job_t> jobs(k_num_jobs);

	for (uint32_t job_index = 0; job_index < k_num_jobs; ++job_index)
	{
		jobs[job_index].dispatch_fun = &square;
		jobs[job_index].input = job_index;

		tree.add(context, jobs[job_index], uint32_t(joblet_priority_t::normal));
	}

	// try_remove is best effort, so nullptr means this attempt found no work. Because only one thread
	// uses the tree here, one loop drains all jobs without retries.
	uint32_t num_dispatched = 0;

	while (joblet_t* joblet = tree.try_remove(context))
	{
		// Convert the returned joblet_t* back to job_t* and invoke it.
		job_t* job = static_cast<job_t*>(joblet);
		job->dispatch_fun(job);

		++num_dispatched;
	}

	bool success = num_dispatched == k_num_jobs;

	for (uint32_t job_index = 0; job_index < k_num_jobs; ++job_index)
	{
		if (!jobs[job_index].has_run || jobs[job_index].output != job_index * job_index)
			success = false;
	}

	// Return cached free entries to the tree before get_stats() or tree destruction. Entries held in a
	// context do not count as free until you flush them.
	context.flush();

	const tree_stats_t stats = tree.get_stats();

	printf("dispatched %u of %u jobs\n", num_dispatched, k_num_jobs);
	printf("tree holds %u joblets and %u free entries\n", stats.num_total_joblets, stats.num_free_entries);

	// Declare context after tree so the context destructor flushes before the tree destructor runs.

	if (!success)
	{
		printf("FAILED\n");
		return 1;
	}

	printf("OK\n");
	return 0;
}
