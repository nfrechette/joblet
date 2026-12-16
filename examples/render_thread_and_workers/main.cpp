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

// Multi-threaded worker pool with a render thread.
//
// Each frame, the render thread adds high-priority frame jobs in a batch, adds low-priority
// background jobs, and helps drain the tree until the frame completes. Worker threads drain the
// tree and sleep when idle.
//
// Key patterns in this example:
//
//   - Best-effort removal: a nullptr from try_remove means this attempt found no work, not that the
//     tree is empty. Workers retry before they sleep.
//   - Caller-owned sleep and wake: the tree owns no threads or synchronization primitives. A
//     generation counter under a mutex avoids lost wakeups.
//   - Strict priority: low-priority background work runs only when no higher-priority work exists.

#include <joblet/joblet_tree.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

using namespace joblet;

using tree_t = joblet_tree_t<4>;
using thread_context_t = tree_t::thread_context_t;
using tree_stats_t = tree_t::tree_stats_t;

namespace
{
	constexpr uint32_t k_num_frames = 60;
	constexpr uint32_t k_num_frame_jobs = 64;
	constexpr uint32_t k_num_background_jobs_per_frame = 4;

	// Empty attempts before a worker sleeps. Each try_remove checks one subtree per priority, so a
	// short retry loop avoids premature sleep without busy-wait overhead.
	constexpr uint32_t k_num_retries_before_parking = 32;

	// Align to k_false_sharing_size because jobs cross threads. Separate cache lines prevent false
	// sharing when two workers modify adjacent jobs.
	struct alignas(k_false_sharing_size) job_t : joblet_t
	{
		using dispatch_t = void (*)(job_t*);

		dispatch_t dispatch_fun = nullptr;

		// Shared frame completion counter. Background jobs leave this null.
		std::atomic<uint32_t>* num_outstanding = nullptr;

		uint32_t input = 0;
		uint32_t output = 0;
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
	std::atomic<uint64_t> g_num_background_jobs_run{ 0 };

	void run_frame_job(job_t* job)
	{
		job->output = compute(job->input);

		g_num_frame_jobs_run.fetch_add(1, std::memory_order_relaxed);

		// Decrement last: the render thread may reuse this job as soon as the counter reaches zero.
		job->num_outstanding->fetch_sub(1, std::memory_order_release);
	}

	void run_background_job(job_t* job)
	{
		job->output = compute(job->input);

		g_num_background_jobs_run.fetch_add(1, std::memory_order_relaxed);
	}

	// Sleep and wake state owned by the caller. The tree manages no threads.
	struct worker_pool_t
	{
		std::mutex mutex;
		std::condition_variable condition;

		// Guarded by mutex. Each batch increments work_generation so a worker that compares against its
		// last seen value cannot miss an early wakeup.
		uint64_t work_generation = 0;
		bool is_running = true;
	};

	// Drain work until k_num_retries_before_parking consecutive misses occur.
	uint32_t drain(tree_t& tree, thread_context_t& context)
	{
		uint32_t num_dispatched = 0;
		uint32_t num_misses = 0;

		while (num_misses < k_num_retries_before_parking)
		{
			joblet_t* joblet = tree.try_remove(context);

			if (joblet == nullptr)
			{
				++num_misses;
				continue;
			}

			num_misses = 0;

			job_t* job = static_cast<job_t*>(joblet);
			job->dispatch_fun(job);

			++num_dispatched;
		}

		return num_dispatched;
	}

	void worker_main(tree_t& tree, thread_context_t& context, worker_pool_t& pool)
	{
		uint64_t last_work_generation = 0;

		while (true)
		{
			drain(tree, context);

			std::unique_lock<std::mutex> lock(pool.mutex);

			pool.condition.wait(lock, [&pool, last_work_generation]
				{
					return !pool.is_running || pool.work_generation != last_work_generation;
				});

			if (!pool.is_running)
				break;

			last_work_generation = pool.work_generation;
		}
	}
}

int main()
{
	// Give each thread its own subtree so workers stay on local memory and avoid contention.
	const uint32_t num_hardware_threads = std::max(std::thread::hardware_concurrency(), 2u);
	const uint32_t num_workers = std::min(num_hardware_threads - 1, tree_t::k_max_subtrees - 1);
	const uint32_t num_threads = num_workers + 1;

	tree_t tree(num_threads);

	if (!tree.is_valid())
	{
		printf("failed to build the tree\n");
		return 1;
	}

	// Bind one context per thread explicitly to subtree thread_index so ownership does not depend on
	// thread start order. A context may be initialized before its thread starts.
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

	// Frame jobs are reused each frame after num_outstanding reaches zero. Background jobs run once.
	std::vector<job_t> frame_jobs(k_num_frame_jobs);
	std::vector<job_t> background_jobs(k_num_frames * k_num_background_jobs_per_frame);

	std::atomic<uint32_t> num_outstanding{ 0 };

	// Build the pointer array once for batch add. job_t* converts implicitly to joblet_t*.
	std::vector<joblet_t*> frame_job_pointers(k_num_frame_jobs);

	for (uint32_t job_index = 0; job_index < k_num_frame_jobs; ++job_index)
	{
		frame_jobs[job_index].dispatch_fun = &run_frame_job;
		frame_jobs[job_index].num_outstanding = &num_outstanding;
		frame_jobs[job_index].input = job_index;

		frame_job_pointers[job_index] = &frame_jobs[job_index];
	}

	for (uint32_t job_index = 0; job_index < background_jobs.size(); ++job_index)
	{
		background_jobs[job_index].dispatch_fun = &run_background_job;
		background_jobs[job_index].input = job_index;
	}

	worker_pool_t pool;
	std::vector<std::thread> workers;
	workers.reserve(num_workers);

	for (uint32_t worker_index = 0; worker_index < num_workers; ++worker_index)
		workers.emplace_back(worker_main, std::ref(tree), std::ref(contexts[worker_index]), std::ref(pool));

	// The frame loop
	uint64_t total_frame_ns = 0;
	uint32_t num_background_jobs_added = 0;

	for (uint32_t frame_index = 0; frame_index < k_num_frames; ++frame_index)
	{
		const std::chrono::steady_clock::time_point frame_begin = std::chrono::steady_clock::now();

		num_outstanding.store(k_num_frame_jobs, std::memory_order_relaxed);

		// Batch add claims a run of free entries and publishes them with far fewer atomics than
		// individual adds. Equal-priority joblets have no guaranteed order among themselves.
		tree.add(render_context, frame_job_pointers.data(), k_num_frame_jobs, uint32_t(joblet_priority_t::high));

		// Add background jobs individually to show the single-joblet overload at a different priority.
		for (uint32_t job_index = 0; job_index < k_num_background_jobs_per_frame; ++job_index)
		{
			tree.add(render_context, background_jobs[num_background_jobs_added], uint32_t(joblet_priority_t::low));
			++num_background_jobs_added;
		}

		// Increment work_generation under the mutex so workers that are about to sleep see the new work.
		{
			std::lock_guard<std::mutex> lock(pool.mutex);
			++pool.work_generation;
		}

		pool.condition.notify_all();

		// Help execute work until the frame completes instead of idle wait.
		while (num_outstanding.load(std::memory_order_acquire) != 0)
		{
			if (joblet_t* joblet = tree.try_remove(render_context))
			{
				job_t* job = static_cast<job_t*>(joblet);
				job->dispatch_fun(job);
			}
		}

		const std::chrono::steady_clock::time_point frame_end = std::chrono::steady_clock::now();
		total_frame_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(frame_end - frame_begin).count());
	}

	const uint64_t num_background_jobs_run_in_frames = g_num_background_jobs_run.load(std::memory_order_relaxed);

	// Stop workers, then drain any background work that remains before tree destruction.
	{
		std::lock_guard<std::mutex> lock(pool.mutex);
		pool.is_running = false;
	}

	pool.condition.notify_all();

	for (std::thread& worker : workers)
		worker.join();

	while (drain(tree, render_context) != 0)
	{
	}

	// Flush every context after all workers join so cached free entries return before get_stats().
	for (thread_context_t& context : contexts)
		context.flush();

	const tree_stats_t stats = tree.get_stats();

	const uint64_t num_frame_jobs_run = g_num_frame_jobs_run.load(std::memory_order_relaxed);
	const uint64_t num_background_jobs_run = g_num_background_jobs_run.load(std::memory_order_relaxed);
	const uint64_t expected_frame_jobs = uint64_t(k_num_frames) * k_num_frame_jobs;

	printf("%u workers plus the render thread over %u subtrees\n", num_workers, num_threads);
	printf("%u frames, %.3f ms per frame on average\n", k_num_frames, double(total_frame_ns) / k_num_frames / 1000000.0);
	printf("frame jobs run: %llu of %llu\n",
		static_cast<unsigned long long>(num_frame_jobs_run), static_cast<unsigned long long>(expected_frame_jobs));
	printf("background jobs run: %llu during the frames, %llu of %u once the frames stopped\n",
		static_cast<unsigned long long>(num_background_jobs_run_in_frames),
		static_cast<unsigned long long>(num_background_jobs_run), num_background_jobs_added);
	printf("tree holds %u joblets at the end\n", stats.num_total_joblets);

	const bool success = num_frame_jobs_run == expected_frame_jobs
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
