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

// Worker pool with the in-tree idle subtree mask (k_idle_wake = true).
//
// This example mirrors event_count_workers, but replaces the external event count with k_idle_wake.
// Because tree.add already executes an atomic publish, it returns a joblet_idle_mask_t directly and
// avoids the extra seq_cst fence on x86.
//
// Key details:
//
//   - Each bit in joblet_idle_mask_t represents one idle subtree (at most one awake worker per
//     subtree). Each subtree owns a sleep slot with a token count so early wakeups are not lost.
//   - claim_idle_worker(idle_mask, preferred_mask) prefers nearby subtrees first, then falls back
//     to any other idle subtree.
//   - If a worker blocks on an external wait, it must hand its subtree to another worker first.
//     See docs/details/idle_subtree_mask.md.

#include <joblet/joblet_tree.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

using namespace joblet;

// Enable k_idle_wake so add returns joblet_idle_mask_t and exposes the idle-wake API.
struct idle_wake_settings_t : joblet_tree_settings_t
{
	static constexpr bool k_idle_wake = true;
};

using tree_t = joblet_tree_t<4, idle_wake_settings_t>;
using thread_context_t = tree_t::thread_context_t;
using tree_stats_t = tree_t::tree_stats_t;

namespace
{
	constexpr uint32_t k_num_frames = 60;
	constexpr uint32_t k_num_frame_jobs = 64;
	constexpr uint32_t k_num_background_jobs_per_frame = 4;

	// Empty attempts before a worker announces idle and sleeps. Short retries avoid OS wakeups
	// between back-to-back adds.
	constexpr uint32_t k_num_retries_before_parking = 32;

	// Synthetic 4-subtree clusters to represent cache topology (such as an L3 cluster or CCX).
	constexpr uint32_t k_subtrees_per_cluster = 4;

	uint64_t cluster_mask_for_subtree(uint32_t subtree_index)
	{
		const uint32_t cluster_start = (subtree_index / k_subtrees_per_cluster) * k_subtrees_per_cluster;
		return ((1ULL << k_subtrees_per_cluster) - 1ULL) << cluster_start;
	}

	struct worker_pool_t;

	// Align to k_false_sharing_size to prevent false sharing across worker threads.
	struct alignas(k_false_sharing_size) job_t : joblet_t
	{
		using dispatch_t = void (*)(job_t*, worker_pool_t&, thread_context_t&, uint64_t);

		dispatch_t dispatch_fun = nullptr;

		// Counts incomplete frame and follow-up jobs. Null for background jobs.
		std::atomic<uint32_t>* num_outstanding = nullptr;

		// Next job scheduled by a frame job. Null for follow-up and background jobs.
		job_t* follow_up = nullptr;

		uint32_t input = 0;
		uint32_t output = 0;
	};

	// Caller-owned sleep slots, one per subtree. The tree tracks only the 64-bit idle mask.
	//
	// Handshake:
	//   - Worker: call announce_idle, retry try_remove, check contains() read-only, then either
	//     cancel_idle (if work was found) or commit_wait followed by cancel_idle after wake.
	//   - Adder: pass the non-zero joblet_idle_mask_t from tree.add to notify, which claims idle
	//     subtrees with claim_idle_worker and deposits a wake token on each claimed slot.
	class idle_wait_t
	{
	public:
		explicit idle_wait_t(uint32_t num_subtrees)
			: m_slots(std::make_unique<slot_t[]>(num_subtrees))
			, m_num_subtrees(num_subtrees)
		{
		}

		// Claim up to max_wakes idle subtrees, with priority for preferred_mask, and wake each one.
		void notify(tree_t& tree, joblet_idle_mask_t idle_mask, uint32_t max_wakes,
			uint64_t preferred_mask = tree_t::k_all_subtrees_mask)
		{
			if (idle_mask == 0)
				return;

			for (uint32_t wake_index = 0; wake_index < max_wakes && idle_mask != 0; ++wake_index)
			{
				const uint32_t subtree_index = tree.claim_idle_worker(idle_mask, preferred_mask);

				if (subtree_index == tree_t::k_no_idle_worker)
					return;	// Other adds already claimed all idle subtrees

				wake_subtree(subtree_index);

				// Remove the claimed bit before the next iteration of a batch wake.
				idle_mask = joblet_idle_mask_t(uint64_t(idle_mask) & ~(1ULL << subtree_index));
			}
		}

		// Sleep on this subtree slot until a wake token arrives or the pool stops.
		bool commit_wait(uint32_t subtree_index)
		{
			slot_t& slot = m_slots[subtree_index];
			std::unique_lock<std::mutex> lock(slot.mutex);

			slot.condition.wait(lock, [&slot]
				{
					return !slot.is_running || slot.num_tokens != 0;
				});

			if (!slot.is_running)
				return false;

			--slot.num_tokens;
			return true;
		}

		void stop()
		{
			for (uint32_t index = 0; index < m_num_subtrees; ++index)
			{
				slot_t& slot = m_slots[index];

				{
					std::lock_guard<std::mutex> lock(slot.mutex);
					slot.is_running = false;
				}

				slot.condition.notify_all();
			}
		}

	private:
		void wake_subtree(uint32_t subtree_index)
		{
			slot_t& slot = m_slots[subtree_index];

			{
				std::lock_guard<std::mutex> lock(slot.mutex);
				++slot.num_tokens;
			}

			slot.condition.notify_one();
		}

		// Isolate each slot on its own cache line so independent subtree wakes do not contend.
		struct alignas(k_false_sharing_size) slot_t
		{
			std::mutex mutex;
			std::condition_variable condition;
			uint32_t num_tokens = 0;
			bool is_running = true;
		};

		std::unique_ptr<slot_t[]> m_slots;
		uint32_t m_num_subtrees = 0;
	};

	struct worker_pool_t
	{
		worker_pool_t(tree_t& tree_to_use, uint32_t num_subtrees)
			: tree(tree_to_use)
			, idle_wait(num_subtrees)
		{
		}

		tree_t& tree;
		idle_wait_t idle_wait;
	};

	// Fixed synthetic workload.
	uint32_t compute(uint32_t value)
	{
		uint32_t result = value;

		for (uint32_t iteration = 0; iteration < 256; ++iteration)
			result = (result * 1664525) + 1013904223;

		return result;
	}

	std::atomic<uint64_t> g_num_frame_jobs_run{ 0 };
	std::atomic<uint64_t> g_num_follow_up_jobs_run{ 0 };
	std::atomic<uint64_t> g_num_background_jobs_run{ 0 };

	void run_follow_up_job(job_t* job, worker_pool_t&, thread_context_t&, uint64_t)
	{
		job->output = compute(job->input);

		g_num_follow_up_jobs_run.fetch_add(1, std::memory_order_relaxed);

		// Decrement last: the render thread may reuse this job once the counter reaches zero.
		job->num_outstanding->fetch_sub(1, std::memory_order_release);
	}

	void run_frame_job(job_t* job, worker_pool_t& pool, thread_context_t& context, uint64_t preferred_mask)
	{
		job->output = compute(job->input);

		// Add the follow-up job and wake a nearby idle worker if any subtree is idle.
		job_t* follow_up = job->follow_up;
		follow_up->input = job->output;

		const joblet_idle_mask_t idle_mask = pool.tree.add(context, *follow_up, uint32_t(joblet_priority_t::high));
		pool.idle_wait.notify(pool.tree, idle_mask, 1, preferred_mask);

		g_num_frame_jobs_run.fetch_add(1, std::memory_order_relaxed);

		// Decrement after tree.add so num_outstanding cannot reach zero before the follow-up is added.
		job->num_outstanding->fetch_sub(1, std::memory_order_release);
	}

	void run_background_job(job_t* job, worker_pool_t&, thread_context_t&, uint64_t)
	{
		job->output = compute(job->input);

		g_num_background_jobs_run.fetch_add(1, std::memory_order_relaxed);
	}

	uint32_t drain(worker_pool_t& pool, thread_context_t& context, uint64_t preferred_mask)
	{
		uint32_t num_dispatched = 0;
		uint32_t num_misses = 0;

		while (num_misses < k_num_retries_before_parking)
		{
			joblet_t* joblet = pool.tree.try_remove(context);

			if (joblet == nullptr)
			{
				++num_misses;
				continue;
			}

			num_misses = 0;

			job_t* job = static_cast<job_t*>(joblet);
			job->dispatch_fun(job, pool, context, preferred_mask);

			++num_dispatched;
		}

		return num_dispatched;
	}

	void worker_main(worker_pool_t& pool, thread_context_t& context, uint32_t subtree_index)
	{
		const uint64_t preferred_mask = cluster_mask_for_subtree(subtree_index);

		while (true)
		{
			drain(pool, context, preferred_mask);

			// Announce idle, then check the tree once more so a concurrent add cannot be missed.
			pool.tree.announce_idle(context);

			if (joblet_t* joblet = pool.tree.try_remove(context))
			{
				// Stay awake. If another thread already claimed our bit, its token simply wakes our
				// next wait early.
				pool.tree.cancel_idle(context);

				job_t* job = static_cast<job_t*>(joblet);
				job->dispatch_fun(job, pool, context, preferred_mask);
				continue;
			}

			// Read-only check after the final removal's clear windows have closed.
			// See docs/details/miss_and_parking_guarantee.md.
			if (pool.tree.contains())
			{
				pool.tree.cancel_idle(context);
				continue;
			}

			if (!pool.idle_wait.commit_wait(subtree_index))
				break;

			// Clear our idle bit in case we woke from a leftover token rather than a fresh claim.
			pool.tree.cancel_idle(context);
		}
	}
}

int main()
{
	const uint32_t num_hardware_threads = std::max(std::thread::hardware_concurrency(), 2u);
	const uint32_t num_workers = std::min(num_hardware_threads - 1, tree_t::k_max_subtrees - 1);
	const uint32_t num_threads = num_workers + 1;

	tree_t tree(num_threads);

	if (!tree.is_valid())
	{
		printf("failed to build the tree\n");
		return 1;
	}

	std::vector<thread_context_t> contexts(num_threads);

	for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
	{
		if (!contexts[thread_index].initialize(tree, thread_index))
		{
			printf("failed to register thread %u with the tree\n", thread_index);
			return 1;
		}
	}

	thread_context_t& render_context = contexts[num_workers];
	const uint64_t render_preferred_mask = cluster_mask_for_subtree(num_workers);

	std::vector<job_t> frame_jobs(k_num_frame_jobs);
	std::vector<job_t> follow_up_jobs(k_num_frame_jobs);
	std::vector<job_t> background_jobs(k_num_frames * k_num_background_jobs_per_frame);

	std::atomic<uint32_t> num_outstanding{ 0 };

	std::vector<joblet_t*> frame_job_pointers(k_num_frame_jobs);

	for (uint32_t job_index = 0; job_index < k_num_frame_jobs; ++job_index)
	{
		follow_up_jobs[job_index].dispatch_fun = &run_follow_up_job;
		follow_up_jobs[job_index].num_outstanding = &num_outstanding;

		frame_jobs[job_index].dispatch_fun = &run_frame_job;
		frame_jobs[job_index].num_outstanding = &num_outstanding;
		frame_jobs[job_index].follow_up = &follow_up_jobs[job_index];
		frame_jobs[job_index].input = job_index;

		frame_job_pointers[job_index] = &frame_jobs[job_index];
	}

	for (uint32_t job_index = 0; job_index < background_jobs.size(); ++job_index)
	{
		background_jobs[job_index].dispatch_fun = &run_background_job;
		background_jobs[job_index].input = job_index;
	}

	worker_pool_t pool(tree, num_threads);
	std::vector<std::thread> workers;
	workers.reserve(num_workers);

	for (uint32_t worker_index = 0; worker_index < num_workers; ++worker_index)
		workers.emplace_back(worker_main, std::ref(pool), std::ref(contexts[worker_index]), worker_index);

	// The frame loop
	uint64_t total_frame_ns = 0;
	uint32_t num_background_jobs_added = 0;

	for (uint32_t frame_index = 0; frame_index < k_num_frames; ++frame_index)
	{
		const std::chrono::steady_clock::time_point frame_begin = std::chrono::steady_clock::now();

		// Count both each frame job and its follow-up job.
		num_outstanding.store(k_num_frame_jobs * 2, std::memory_order_relaxed);

		// Batch add returns the idle mask after its final publish; prefer workers in this cluster.
		const joblet_idle_mask_t batch_idle_mask = tree.add(render_context, frame_job_pointers.data(), k_num_frame_jobs, uint32_t(joblet_priority_t::high));
		pool.idle_wait.notify(tree, batch_idle_mask, k_num_frame_jobs, render_preferred_mask);

		for (uint32_t job_index = 0; job_index < k_num_background_jobs_per_frame; ++job_index)
		{
			const joblet_idle_mask_t bg_idle_mask = tree.add(render_context, background_jobs[num_background_jobs_added], uint32_t(joblet_priority_t::low));
			pool.idle_wait.notify(tree, bg_idle_mask, 1, render_preferred_mask);
			++num_background_jobs_added;
		}

		// Help execute work until the frame completes.
		while (num_outstanding.load(std::memory_order_acquire) != 0)
		{
			if (joblet_t* joblet = tree.try_remove(render_context))
			{
				job_t* job = static_cast<job_t*>(joblet);
				job->dispatch_fun(job, pool, render_context, render_preferred_mask);
			}
		}

		const std::chrono::steady_clock::time_point frame_end = std::chrono::steady_clock::now();
		total_frame_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(frame_end - frame_begin).count());
	}

	const uint64_t num_background_jobs_run_in_frames = g_num_background_jobs_run.load(std::memory_order_relaxed);

	// Stop workers and drain any background work that remains before the tree destructor runs.
	pool.idle_wait.stop();

	for (std::thread& worker : workers)
		worker.join();

	while (drain(pool, render_context, render_preferred_mask) != 0)
	{
	}

	for (thread_context_t& context : contexts)
		context.flush();

	const tree_stats_t stats = tree.get_stats();

	const uint64_t num_frame_jobs_run = g_num_frame_jobs_run.load(std::memory_order_relaxed);
	const uint64_t num_follow_up_jobs_run = g_num_follow_up_jobs_run.load(std::memory_order_relaxed);
	const uint64_t num_background_jobs_run = g_num_background_jobs_run.load(std::memory_order_relaxed);
	const uint64_t expected_frame_jobs = uint64_t(k_num_frames) * k_num_frame_jobs;

	printf("%u workers plus the render thread over %u subtrees\n", num_workers, num_threads);
	printf("%u frames, %.3f ms per frame on average\n", k_num_frames, double(total_frame_ns) / k_num_frames / 1000000.0);
	printf("frame jobs run: %llu of %llu, follow up jobs run: %llu of %llu\n",
		static_cast<unsigned long long>(num_frame_jobs_run), static_cast<unsigned long long>(expected_frame_jobs),
		static_cast<unsigned long long>(num_follow_up_jobs_run), static_cast<unsigned long long>(expected_frame_jobs));
	printf("background jobs run: %llu during the frames, %llu of %u once the frames stopped\n",
		static_cast<unsigned long long>(num_background_jobs_run_in_frames),
		static_cast<unsigned long long>(num_background_jobs_run), num_background_jobs_added);
	printf("tree holds %u joblets at the end\n", stats.num_total_joblets);

	const bool success = num_frame_jobs_run == expected_frame_jobs
		&& num_follow_up_jobs_run == expected_frame_jobs
		&& num_background_jobs_run == num_background_jobs_added
		&& stats.num_total_joblets == 0;

	if (!success)
	{
		printf("FAILED\n");
		return 1;
	}

	printf("OK\n");
	return 0;
}
