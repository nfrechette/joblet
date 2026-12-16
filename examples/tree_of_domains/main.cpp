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

// Multi-domain tree for machines with more than 64 workers or multiple L3 cache clusters.
//
// The default single-domain tree uses one 64-bit root mask per priority and supports at most 64
// subtrees. Set k_topology = joblet_tree_topology_t::multi_domain to add a domain level (up to
// 64 domains of 1 to 64 subtrees each, 4096 subtrees total).
//
// Map each L3 cache cluster to one domain so local empty/non-empty transitions stay within the
// domain mask and touch the root mask only when a full domain transitions. On single-cluster
// machines with 64 or fewer threads, keep the default topology. See docs/benchmarks/topology.md.
//
// One thread drives all contexts here so the output is deterministic. Read steal_order first.

#include <joblet/joblet_tree.h>

#include <cstdint>
#include <cstdio>
#include <vector>

using namespace joblet;

namespace
{
	struct domain_settings_t : joblet_tree_settings_t
	{
		static constexpr joblet_tree_topology_t k_topology = joblet_tree_topology_t::multi_domain;
	};

	using tree_t = joblet_tree_t<4, domain_settings_t>;
	using thread_context_t = tree_t::thread_context_t;
	using tree_stats_t = tree_t::tree_stats_t;

	// Synthetic topology: 72 workers across four 16-thread clusters and one 8-thread cluster.
	// Subtrees within a domain are contiguous, so pin threads of each cluster to adjacent indices.
	constexpr uint32_t k_domain_sizes[] = { 16, 16, 16, 16, 8 };
	constexpr uint32_t k_num_domains = uint32_t(sizeof(k_domain_sizes) / sizeof(k_domain_sizes[0]));
	constexpr uint32_t k_num_workers = 72;

	// Masked try_remove can miss once on a stale local subtree bit before it clears that bit.
	constexpr uint32_t k_num_attempts = 4;

	struct job_t : joblet_t
	{
		uint32_t owner = 0;
		uint32_t priority = 0;
	};

	const char* priority_name(uint32_t priority)
	{
		static const char* const k_names[] = { "realtime", "high", "normal", "low" };
		return k_names[priority];
	}

	// In a multi-domain tree, bit N of steal_mask selects domain N (not subtree N). The worker's own
	// subtree is always checked first regardless of steal_mask.
	job_t* try_take(tree_t& tree, thread_context_t& context, uint64_t steal_mask)
	{
		for (uint32_t attempt = 0; attempt < k_num_attempts; ++attempt)
		{
			if (joblet_t* joblet = tree.try_remove(context, tree_t::k_all_priorities_mask, steal_mask))
				return static_cast<job_t*>(joblet);
		}

		return nullptr;
	}

	void report(const tree_t& tree, uint32_t worker, const job_t* job)
	{
		printf("  worker %u (domain %u) takes a %s job of worker %u (domain %u)\n", worker, tree.domain_index_of(worker),
			priority_name(job->priority), job->owner, tree.domain_index_of(job->owner));
	}
}

int main()
{
	printf("The default tree holds up to %u subtrees, and a tree of domains up to %u.\n",
		joblet_tree_t<4>::k_max_subtrees, tree_t::k_max_subtrees);

	// Each domain size must be in [1, 64]; split clusters larger than 64 threads across two domains.
	tree_t tree(k_domain_sizes, k_num_domains);

	if (!tree.is_valid() || tree.get_num_domains() != k_num_domains || tree.get_domain_size(4) != 8)
	{
		printf("Failed to build the tree of domains\n");
		return 1;
	}

	// Allocate fixed-size vectors up front because contexts and joblets cannot move.
	std::vector<thread_context_t> contexts(k_num_workers);
	for (uint32_t worker = 0; worker < k_num_workers; ++worker)
	{
		if (!contexts[worker].initialize(tree, worker))
		{
			printf("Failed to bind worker %u to its subtree\n", worker);
			return 1;
		}
	}

	std::vector<job_t> jobs(k_num_workers + 5);
	uint32_t num_jobs_used = 0;

	const auto add_job = [&](uint32_t owner, joblet_priority_t priority) -> job_t&
	{
		job_t& job = jobs[num_jobs_used++];
		job.owner = owner;
		job.priority = uint32_t(priority);
		tree.add(contexts[owner], job, job.priority);
		return job;
	};

	// Case 1: All 72 workers own dedicated subtrees and recover their own jobs without contention.
	for (uint32_t worker = 0; worker < k_num_workers; ++worker)
		add_job(worker, joblet_priority_t::normal);

	for (uint32_t worker = 0; worker < k_num_workers; ++worker)
	{
		const job_t* job = static_cast<job_t*>(tree.try_remove(contexts[worker]));
		if (job == nullptr || job->owner != worker)
		{
			printf("Worker %u did not take its own job\n", worker);
			return 1;
		}
	}

	printf("72 workers in 5 domains each took back their own job.\n");

	// Case 2: Steal within the local domain first before domain 2.
	constexpr uint32_t k_worker = 0;
	thread_context_t& context = contexts[k_worker];
	const uint64_t own_domain_mask = 1ULL << tree.domain_index_of(k_worker);

	printf("Worker 0 has nothing of its own. Worker 9 in its domain and worker 40 in domain 2 hold a job.\n");
	const job_t& near_job = add_job(9, joblet_priority_t::low);
	const job_t& far_job = add_job(40, joblet_priority_t::low);

	job_t* job = try_take(tree, context, own_domain_mask);
	if (job != &near_job)
	{
		printf("Worker 0 did not take the job of its own domain first\n");
		return 1;
	}
	report(tree, k_worker, job);

	// Case 3: Local domain is empty, so worker 0 misses, then widens its mask to steal from domain 2.
	if (try_take(tree, context, own_domain_mask) != nullptr)
	{
		printf("Worker 0 took work outside of its own domain\n");
		return 1;
	}

	printf("Worker 0 misses in its own domain, and widens its mask to every domain.\n");
	job = try_take(tree, context, tree_t::k_all_subtrees_mask);
	if (job != &far_job)
	{
		printf("Worker 0 did not take the job of domain 2\n");
		return 1;
	}
	report(tree, k_worker, job);

	// Case 4: Strict priority overrides the steal mask. Worker 0 steals the remote realtime job
	// before its own local low-priority jobs.
	printf("Worker 0 holds low work, and a realtime job arrives in domain 4.\n");
	add_job(k_worker, joblet_priority_t::low);
	add_job(k_worker, joblet_priority_t::low);
	const job_t& realtime_job = add_job(70, joblet_priority_t::realtime);

	job = try_take(tree, context, own_domain_mask);
	if (job != &realtime_job)
	{
		printf("Worker 0 did not take the realtime job of domain 4 first\n");
		return 1;
	}
	report(tree, k_worker, job);

	for (uint32_t index = 0; index < 2; ++index)
	{
		job = try_take(tree, context, own_domain_mask);
		if (job == nullptr || job->owner != k_worker || job->priority != uint32_t(joblet_priority_t::low))
		{
			printf("Worker 0 did not take its own low work after the realtime job\n");
			return 1;
		}
		report(tree, k_worker, job);
	}

	for (thread_context_t& worker_context : contexts)
		worker_context.flush();

	const tree_stats_t stats = tree.get_stats();
	if (num_jobs_used != jobs.size() || stats.num_total_joblets != 0)
	{
		printf("The tree still holds %u joblets\n", stats.num_total_joblets);
		return 1;
	}

	printf("Done: every job ran, and worker 0 stole in its own domain first.\n");
	return 0;
}
