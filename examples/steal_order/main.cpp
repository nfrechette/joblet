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

// Topology-aware steal order with the masked try_remove overload.
//
// When jobs own large data sets, remote steals cause cache misses. A worker can prefer nearby
// subtrees first (SMT sibling, then L3 cluster, then all subtrees) and widen its steal mask only
// after a short wait.
//
// The tree itself is topology-agnostic; callers encode their hardware topology in the steal mask.
// Use this pattern for data-heavy work on pinned threads, and keep default try_remove for small
// jobs. See docs/details/steal_order_policies.md.
//
// One thread drives all contexts with a synthetic clock so the output is deterministic.

#include <joblet/joblet_tree.h>

#include <cstdint>
#include <cstdio>
#include <vector>

using namespace joblet;

namespace
{
	using tree_t = joblet_tree_t<4>;
	using thread_context_t = tree_t::thread_context_t;
	using tree_stats_t = tree_t::tree_stats_t;

	// Synthetic pinned topology: 4 cores x 2 SMT threads, 2 cores per L3 cluster.
	// Real programs query the OS topology (such as GetLogicalProcessorInformationEx on Windows).
	// On platforms without thread affinity (such as Apple Silicon), use the default try_remove.
	constexpr uint32_t k_num_workers = 8;
	constexpr uint32_t k_threads_per_core = 2;
	constexpr uint32_t k_cores_per_cluster = 2;

	uint32_t core_of(uint32_t worker) { return worker / k_threads_per_core; }
	uint32_t cluster_of(uint32_t worker) { return core_of(worker) / k_cores_per_cluster; }

	// Tiers: 0 = SMT sibling, 1 = L3 cluster, 2 = all workers.
	constexpr uint32_t k_num_tiers = 3;

	// Wait threshold before a worker widens to the next tier.
	constexpr uint64_t k_widen_after_ns = 250;

	// Bit N maps to subtree N. A worker's own subtree is always checked first regardless of the mask.
	struct steal_tiers_t
	{
		uint64_t masks[k_num_tiers] = {};
	};

	steal_tiers_t build_tiers(uint32_t worker)
	{
		steal_tiers_t tiers;

		for (uint32_t other = 0; other < k_num_workers; ++other)
		{
			if (other == worker)
				continue;

			if (core_of(other) == core_of(worker))
				tiers.masks[0] |= 1ULL << other;

			if (cluster_of(other) == cluster_of(worker))
				tiers.masks[1] |= 1ULL << other;
		}

		tiers.masks[2] = tree_t::k_all_subtrees_mask;
		return tiers;
	}

	// Per-worker steal state. Any hit resets to tier 0; misses beyond k_widen_after_ns widen by one
	// tier. A narrow steal mask never hides higher-priority work: try_remove always obeys strict
	// priority first.
	struct steal_policy_t
	{
		tree_t& tree;
		thread_context_t& context;
		steal_tiers_t tiers;
		uint32_t tier = 0;
		bool is_waiting = false;
		uint64_t wait_start_ns = 0;

		// Real workers read the CPU cycle counter on misses instead of an OS clock.
		joblet_t* try_acquire(uint64_t now_ns)
		{
			joblet_t* joblet = tree.try_remove(context, tree_t::k_all_priorities_mask, tiers.masks[tier]);

			if (joblet != nullptr)
			{
				tier = 0;
				is_waiting = false;
				return joblet;
			}

			if (!is_waiting)
			{
				is_waiting = true;
				wait_start_ns = now_ns;
			}
			else if (now_ns - wait_start_ns >= k_widen_after_ns && tier + 1 < k_num_tiers)
			{
				++tier;
				wait_start_ns = now_ns;
			}

			return nullptr;
		}
	};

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

	const char* distance_name(uint32_t worker, uint32_t owner)
	{
		if (owner == worker)
			return "its own subtree";
		if (core_of(owner) == core_of(worker))
			return "the other thread of its core";
		if (cluster_of(owner) == cluster_of(worker))
			return "its cluster";
		return "the other cluster";
	}

	job_t* to_job(joblet_t* joblet)
	{
		return static_cast<job_t*>(joblet);
	}

	// Poll the policy in fixed steps to simulate a busy-wait loop.
	job_t* wait_for_job(steal_policy_t& policy, uint64_t& now_ns, uint64_t step_ns, uint64_t limit_ns)
	{
		for (const uint64_t end_ns = now_ns + limit_ns; now_ns <= end_ns; now_ns += step_ns)
		{
			if (joblet_t* joblet = policy.try_acquire(now_ns))
				return to_job(joblet);
		}

		return nullptr;
	}

	void report(uint32_t worker, const job_t* job, uint64_t now_ns)
	{
		printf("  t = %4lluns: worker %u takes a %s job from %s, worker %u\n", (unsigned long long)now_ns, worker,
			priority_name(job->priority), distance_name(worker, job->owner), job->owner);
	}
}

int main()
{
	tree_t tree(k_num_workers);

	if (!tree.is_valid())
	{
		printf("Failed to allocate the tree\n");
		return 1;
	}

	// Allocate fixed-size vectors up front because contexts and joblets cannot move.
	std::vector<thread_context_t> contexts(k_num_workers);
	for (uint32_t worker = 0; worker < k_num_workers; ++worker)
		contexts[worker].initialize(tree, worker);

	std::vector<job_t> jobs(6);
	uint32_t num_jobs_used = 0;

	const auto add_job = [&](uint32_t owner, joblet_priority_t priority) -> job_t&
	{
		job_t& job = jobs[num_jobs_used++];
		job.owner = owner;
		job.priority = uint32_t(priority);
		tree.add(contexts[owner], job, job.priority);
		return job;
	};

	// Track worker 0. Tiers: {1}, {1, 2, 3}, all.
	constexpr uint32_t k_worker = 0;
	steal_policy_t policy{ tree, contexts[k_worker], build_tiers(k_worker) };

	constexpr uint64_t k_step_ns = 100;
	uint64_t now_ns = 0;

	// Case 1: Worker 0 takes local work first, even when cluster and remote work exist.
	printf("Worker 0 holds a job, and so do worker 3 in its cluster and worker 5 in the other cluster.\n");
	add_job(k_worker, joblet_priority_t::low);
	const job_t& cluster_job = add_job(3, joblet_priority_t::low);
	const job_t& far_job = add_job(5, joblet_priority_t::low);

	job_t* job = wait_for_job(policy, now_ns, k_step_ns, 0);
	if (job == nullptr || job->owner != k_worker)
	{
		printf("Worker 0 did not take its own job first\n");
		return 1;
	}
	report(k_worker, job, now_ns);

	// Case 2: Local subtree and SMT sibling are empty. After one wait, worker 0 widens to its cluster.
	printf("Worker 0 has nothing of its own. It waits, then steals from its cluster.\n");
	now_ns += k_step_ns;
	const uint64_t first_wait_ns = now_ns;

	job = wait_for_job(policy, now_ns, k_step_ns, 2000);
	if (job != &cluster_job || now_ns - first_wait_ns < k_widen_after_ns)
	{
		printf("Worker 0 did not wait one tier and then take the job of its cluster\n");
		return 1;
	}
	report(k_worker, job, now_ns);

	// Case 3: Only the remote cluster has work. Worker 0 waits two tiers before it steals remotely.
	printf("Only the other cluster holds work. Worker 0 waits two tiers before it steals there.\n");
	now_ns += k_step_ns;
	const uint64_t second_wait_ns = now_ns;

	job = wait_for_job(policy, now_ns, k_step_ns, 2000);
	if (job != &far_job || now_ns - second_wait_ns < 2 * k_widen_after_ns)
	{
		printf("Worker 0 did not wait two tiers and then take the job of the other cluster\n");
		return 1;
	}
	report(k_worker, job, now_ns);

	// Case 4: Strict priority overrides the steal mask. Even at tier 0 with local low work, worker 0
	// steals the remote realtime job first.
	printf("Worker 0 holds low work, and a realtime job arrives in the other cluster.\n");
	add_job(k_worker, joblet_priority_t::low);
	add_job(k_worker, joblet_priority_t::low);
	const job_t& realtime_job = add_job(6, joblet_priority_t::realtime);

	now_ns += k_step_ns;
	job = wait_for_job(policy, now_ns, k_step_ns, 0);
	if (job != &realtime_job || policy.tier != 0)
	{
		printf("Worker 0 did not take the realtime job first, at its first tier\n");
		return 1;
	}
	report(k_worker, job, now_ns);

	for (uint32_t index = 0; index < 2; ++index)
	{
		now_ns += k_step_ns;
		job = wait_for_job(policy, now_ns, k_step_ns, 0);
		if (job == nullptr || job->owner != k_worker || job->priority != uint32_t(joblet_priority_t::low))
		{
			printf("Worker 0 did not take its own low work after the realtime job\n");
			return 1;
		}
		report(k_worker, job, now_ns);
	}

	for (thread_context_t& context : contexts)
		context.flush();

	const tree_stats_t stats = tree.get_stats();
	if (num_jobs_used != jobs.size() || stats.num_total_joblets != 0)
	{
		printf("The tree still holds %u joblets\n", stats.num_total_joblets);
		return 1;
	}

	printf("Done: worker 0 took 6 jobs in the steal order, and the realtime job first.\n");
	return 0;
}
