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

// Worker pool with follow-up jobs and an event count for lock-free wakeup checks.
//
// This example extends render_thread_and_workers in two ways:
//
//   - Jobs add follow-up work while they run, so every add must notify idle workers.
//   - An event count replaces the mutex on the hot path. When no worker sleeps, notify pays only
//     one seq_cst fence and one atomic load instead of a mutex lock.
//
// This handshake is safe because joblet_tree_t guarantees that a try_remove miss happens only while
// another in-flight call holds or publishes the joblet. See docs/details/miss_and_parking_guarantee.md.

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

	// Empty attempts before a worker sleeps. Short retries avoid an expensive OS wakeup between
	// back-to-back adds.
	constexpr uint32_t k_num_retries_before_parking = 32;

	struct worker_pool_t;

	// Align to k_false_sharing_size to prevent false sharing across worker threads.
	struct alignas(k_false_sharing_size) job_t : joblet_t
	{
		using dispatch_t = void (*)(job_t*, worker_pool_t&, thread_context_t&);

		dispatch_t dispatch_fun = nullptr;

		// Counts incomplete frame and follow-up jobs. Null for background jobs.
		std::atomic<uint32_t>* num_outstanding = nullptr;

		// Next job scheduled by a frame job. Null for follow-up and background jobs.
		job_t* follow_up = nullptr;

		uint32_t input = 0;
		uint32_t output = 0;
	};

	// Caller-owned event count for worker sleep and wake.
	//
	// Store-load handshake: a worker announces itself, issues a seq_cst fence, and retries
	// try_remove; an adder publishes work, issues a seq_cst fence, and reads m_num_waiters. At least
	// one side observes the other.
	class event_count_t
	{
	public:
		// Call after tree.add returns. Wakes up to num_added idle workers.
		void notify(uint32_t num_added)
		{
			// Order the m_num_waiters load after the tree.add publish so neither side can miss the other.
			std::atomic_thread_fence(std::memory_order_seq_cst);

			// Fast path: skip the mutex when all workers are awake.
			const uint32_t num_waiters = m_num_waiters.load(std::memory_order_relaxed);
			if (num_waiters == 0)
				return;

			// Advance m_generation under the mutex so workers between prepare_wait and commit_wait wake up.
			{
				std::lock_guard<std::mutex> lock(m_mutex);
				m_generation.store(m_generation.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
			}

			if (num_added >= num_waiters)
			{
				m_condition.notify_all();
			}
			else
			{
				for (uint32_t index = 0; index < num_added; ++index)
					m_condition.notify_one();
			}
		}

		// Announce intent to sleep. Call try_remove once after this, then cancel_wait or commit_wait.
		uint64_t prepare_wait()
		{
			m_num_waiters.fetch_add(1, std::memory_order_seq_cst);
			const uint64_t seen_generation = m_generation.load(std::memory_order_relaxed);

			// Order the follow-up try_remove after m_num_waiters.fetch_add. On ARMv8.3+, try_remove uses
			// ldapr, which can reorder ahead of a release store without this seq_cst fence.
			std::atomic_thread_fence(std::memory_order_seq_cst);

			return seen_generation;
		}

		void cancel_wait()
		{
			m_num_waiters.fetch_sub(1, std::memory_order_relaxed);
		}

		// Sleep unless m_generation changed after prepare_wait. Returns false on shutdown.
		bool commit_wait(uint64_t seen_generation)
		{
			bool is_running = true;

			{
				std::unique_lock<std::mutex> lock(m_mutex);

				m_condition.wait(lock, [this, seen_generation]
					{
						return !m_is_running || m_generation.load(std::memory_order_relaxed) != seen_generation;
					});

				is_running = m_is_running;
			}

			m_num_waiters.fetch_sub(1, std::memory_order_relaxed);
			return is_running;
		}

		void stop()
		{
			{
				std::lock_guard<std::mutex> lock(m_mutex);
				m_is_running = false;
			}

			m_condition.notify_all();
		}

	private:
		std::mutex m_mutex;
		std::condition_variable m_condition;

		bool m_is_running = true;	// Guarded by m_mutex

		// Written under m_mutex; read lock-free in prepare_wait to capture a lower bound.
		std::atomic<uint64_t> m_generation{ 0 };

		// Isolated on its own cache line because every add reads it on the fast path.
		alignas(k_false_sharing_size) std::atomic<uint32_t> m_num_waiters{ 0 };
	};

	struct worker_pool_t
	{
		explicit worker_pool_t(tree_t& tree_to_use) : tree(tree_to_use) {}

		tree_t& tree;
		event_count_t event_count;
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

	void run_follow_up_job(job_t* job, worker_pool_t&, thread_context_t&)
	{
		job->output = compute(job->input);

		g_num_follow_up_jobs_run.fetch_add(1, std::memory_order_relaxed);

		// Decrement last: the render thread may reuse this job once the counter reaches zero.
		job->num_outstanding->fetch_sub(1, std::memory_order_release);
	}

	void run_frame_job(job_t* job, worker_pool_t& pool, thread_context_t& context)
	{
		job->output = compute(job->input);

		// Schedule the follow-up job and notify an idle worker if one exists.
		job_t* follow_up = job->follow_up;
		follow_up->input = job->output;

		pool.tree.add(context, *follow_up, uint32_t(joblet_priority_t::high));
		pool.event_count.notify(1);

		g_num_frame_jobs_run.fetch_add(1, std::memory_order_relaxed);

		// Decrement after tree.add so num_outstanding cannot reach zero before the follow-up is added.
		job->num_outstanding->fetch_sub(1, std::memory_order_release);
	}

	void run_background_job(job_t* job, worker_pool_t&, thread_context_t&)
	{
		job->output = compute(job->input);

		g_num_background_jobs_run.fetch_add(1, std::memory_order_relaxed);
	}

	// Drain work until k_num_retries_before_parking consecutive misses occur.
	uint32_t drain(worker_pool_t& pool, thread_context_t& context)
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
			job->dispatch_fun(job, pool, context);

			++num_dispatched;
		}

		return num_dispatched;
	}

	void worker_main(worker_pool_t& pool, thread_context_t& context)
	{
		while (true)
		{
			drain(pool, context);

			// Announce wait, then check the tree once more to catch any add that ran before prepare_wait.
			const uint64_t seen_generation = pool.event_count.prepare_wait();

			if (joblet_t* joblet = pool.tree.try_remove(context))
			{
				pool.event_count.cancel_wait();

				job_t* job = static_cast<job_t*>(joblet);
				job->dispatch_fun(job, pool, context);
				continue;
			}

			if (!pool.event_count.commit_wait(seen_generation))
				break;
		}
	}
}

int main()
{
	// Give each thread one subtree. Default try_remove keeps the event-count guarantee on any layout.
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

	// Frame and follow-up jobs are reused each frame after num_outstanding reaches zero.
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

	worker_pool_t pool(tree);
	std::vector<std::thread> workers;
	workers.reserve(num_workers);

	for (uint32_t worker_index = 0; worker_index < num_workers; ++worker_index)
		workers.emplace_back(worker_main, std::ref(pool), std::ref(contexts[worker_index]));

	// The frame loop
	uint64_t total_frame_ns = 0;
	uint32_t num_background_jobs_added = 0;

	for (uint32_t frame_index = 0; frame_index < k_num_frames; ++frame_index)
	{
		const std::chrono::steady_clock::time_point frame_begin = std::chrono::steady_clock::now();

		// Count both each frame job and its follow-up job.
		num_outstanding.store(k_num_frame_jobs * 2, std::memory_order_relaxed);

		// Add the frame batch and wake up to one worker per added joblet.
		tree.add(render_context, frame_job_pointers.data(), k_num_frame_jobs, uint32_t(joblet_priority_t::high));
		pool.event_count.notify(k_num_frame_jobs);

		for (uint32_t job_index = 0; job_index < k_num_background_jobs_per_frame; ++job_index)
		{
			tree.add(render_context, background_jobs[num_background_jobs_added], uint32_t(joblet_priority_t::low));
			pool.event_count.notify(1);
			++num_background_jobs_added;
		}

		// Help execute work until the frame completes.
		while (num_outstanding.load(std::memory_order_acquire) != 0)
		{
			if (joblet_t* joblet = tree.try_remove(render_context))
			{
				job_t* job = static_cast<job_t*>(joblet);
				job->dispatch_fun(job, pool, render_context);
			}
		}

		const std::chrono::steady_clock::time_point frame_end = std::chrono::steady_clock::now();
		total_frame_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(frame_end - frame_begin).count());
	}

	const uint64_t num_background_jobs_run_in_frames = g_num_background_jobs_run.load(std::memory_order_relaxed);

	// Stop workers and drain any background work that remains before tree destruction.
	pool.event_count.stop();

	for (std::thread& worker : workers)
		worker.join();

	while (drain(pool, render_context) != 0)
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
