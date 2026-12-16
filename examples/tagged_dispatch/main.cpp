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

// Dispatch work with the 3-bit tag stored by the tree.
//
// Set k_joblet_tags = true to attach a 3-bit tag to each joblet from add to try_remove. The tag
// identifies the concrete job type here, so each job struct stores only its payload -- no function
// pointer and no vtable.
//
// The tree uses no extra memory for tags: they ride in the low bits of the entry pointer and in the
// joblet state word on spill lists. This example overflows one subtree to verify that tags survive
// spill lists. Read function_pointer_dispatch and tree_settings first.

#include <joblet/joblet_tree.h>

#include <cstdint>
#include <cstdio>
#include <vector>

using namespace joblet;

namespace
{
	// With k_joblet_tags enabled, add and try_remove use joblet_ptr_t instead of joblet_t*.
	struct tagged_settings_t : joblet_tree_settings_t
	{
		static constexpr bool k_joblet_tags = true;
	};

	using tree_t = joblet_tree_t<4, tagged_settings_t>;
	using thread_context_t = tree_t::thread_context_t;
	using tree_stats_t = tree_t::tree_stats_t;

	// Three bits support up to eight caller-defined kinds.
	enum class job_kind_t : uint32_t
	{
		integrate,
		mix,
		count,
	};

	static_assert(uint32_t(job_kind_t::count) <= k_joblet_max_tag, "every kind has to fit in a tag");

	// Plain payload structs without function pointers or virtual functions.
	struct integrate_job_t : joblet_t
	{
		float position = 0.0F;
		float velocity = 0.0F;
	};

	struct mix_job_t : joblet_t
	{
		uint32_t left = 0;
		uint32_t right = 0;
		uint32_t mixed = 0;
	};

	struct count_job_t : joblet_t
	{
		uint32_t num_runs = 0;
	};

	void run(integrate_job_t& job) { job.position += job.velocity; }
	void run(mix_job_t& job) { job.mixed = (job.left + job.right) / 2; }
	void run(count_job_t& job) { ++job.num_runs; }

	// Unpack the tag and joblet pointer from joblet_ptr_t, then cast to the exact type.
	void dispatch(joblet_ptr_t joblet)
	{
		switch (job_kind_t(get_joblet_tag(joblet)))
		{
		case job_kind_t::integrate:
			run(*static_cast<integrate_job_t*>(get_joblet(joblet)));
			break;
		case job_kind_t::mix:
			run(*static_cast<mix_job_t*>(get_joblet(joblet)));
			break;
		case job_kind_t::count:
			run(*static_cast<count_job_t*>(get_joblet(joblet)));
			break;
		}
	}
}

int main()
{
	// 6000 jobs exceed one subtree (4096 entries), so excess jobs spill and test tag preservation.
	constexpr uint32_t k_num_jobs_per_kind = 2000;
	constexpr uint32_t k_num_jobs = 3 * k_num_jobs_per_kind;

	tree_t tree(1);
	thread_context_t context;

	if (!tree.is_valid() || !context.initialize(tree))
	{
		printf("failed to build the tree\n");
		return 1;
	}

	std::vector<integrate_job_t> integrate_jobs(k_num_jobs_per_kind);
	std::vector<mix_job_t> mix_jobs(k_num_jobs_per_kind);
	std::vector<count_job_t> count_jobs(k_num_jobs_per_kind);

	// Pack each joblet and its tag into one joblet_ptr_t. The tag has no default, so the compiler
	// enforces that every add supplies one.
	for (uint32_t job_index = 0; job_index < k_num_jobs_per_kind; ++job_index)
	{
		integrate_jobs[job_index].position = float(job_index);
		integrate_jobs[job_index].velocity = 1.0F;
		mix_jobs[job_index].left = job_index;
		mix_jobs[job_index].right = job_index + 2;

		const uint32_t priority = job_index % tree_t::k_num_priorities;

		tree.add(context, make_joblet_ptr(integrate_jobs[job_index], uint32_t(job_kind_t::integrate)), priority);
		tree.add(context, make_joblet_ptr(mix_jobs[job_index], uint32_t(job_kind_t::mix)), priority);
		tree.add(context, make_joblet_ptr(count_jobs[job_index], uint32_t(job_kind_t::count)), priority);
	}

	const tree_stats_t full_stats = tree.get_stats();

	// joblet_ptr_t converts to bool; false means try_remove found no work.
	uint32_t num_dispatched = 0;

	while (joblet_ptr_t joblet = tree.try_remove(context))
	{
		dispatch(joblet);
		++num_dispatched;
	}

	// Verify that spill occurred and every job ran with its exact type.
	bool success = num_dispatched == k_num_jobs && full_stats.num_spilled_joblets != 0;

	for (uint32_t job_index = 0; job_index < k_num_jobs_per_kind; ++job_index)
	{
		if (integrate_jobs[job_index].position != float(job_index) + 1.0F)
			success = false;

		if (mix_jobs[job_index].mixed != job_index + 1)
			success = false;

		if (count_jobs[job_index].num_runs != 1)
			success = false;
	}

	context.flush();

	const tree_stats_t stats = tree.get_stats();

	printf("added %u jobs of 3 kinds to a tree of %u entries, %u of them spilled\n",
		k_num_jobs, tree_t::k_num_joblets_per_subtree, full_stats.num_spilled_joblets);
	printf("dispatched %u jobs on their tags\n", num_dispatched);
	printf("tree holds %u joblets and %u free entries\n", stats.num_total_joblets, stats.num_free_entries);

	if (!success || stats.num_total_joblets != 0)
	{
		printf("FAILED\n");
		return 1;
	}

	printf("OK\n");
	return 0;
}
