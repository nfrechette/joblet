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

// Prevent low-priority starvation with a boost heartbeat and cooperative yield.
//
// joblet_tree_t enforces strict priority: while high-priority work exists, workers never take
// low-priority work. A continuous high-priority stream therefore starves low-priority work.
//
// This program runs the same stream twice: first without a heartbeat (low work stalls), then with
// a heartbeat thread that calls boost_n on a timer to raise joblets one priority per tick.
//
// Key details:
//
//   - The heartbeat uses joblet_boost_context_t, which owns no subtree and never removes work.
//   - boost_n never promotes work into realtime, so realtime latency stays protected.
//   - Long jobs can call contains_below(priority) between slices and re-add themselves at their
//     original priority when higher-priority work arrives.
//   - boost_n raises priority and keeps each joblet in its subtree. Here all work enters the
//     workers' own subtrees so workers find boosted jobs right beside their local high-priority stream.

#include <joblet/joblet_tree.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <vector>

using namespace joblet;

using tree_t = joblet_tree_t<4>;
using thread_context_t = tree_t::thread_context_t;
using tree_stats_t = tree_t::tree_stats_t;
using boost_context_t = tree_t::boost_context_t;

namespace
{
	constexpr uint32_t k_num_background_jobs = 32;
	constexpr uint32_t k_num_long_job_slices = 8;

	// Duration of the initial run without a heartbeat.
	constexpr std::chrono::milliseconds k_starvation_window{ 20 };

	// Raise up to 2 joblets per priority every 1ms. A low job needs two ticks to reach high.
	constexpr std::chrono::milliseconds k_heartbeat_period{ 1 };
	constexpr uint32_t k_num_boosted_per_tick = 2;

	// Safety timeout for the boosted run.
	constexpr std::chrono::seconds k_timeout{ 5 };

	struct worker_t;

	// Align to k_false_sharing_size because jobs cross threads.
	struct alignas(k_false_sharing_size) job_t : joblet_t
	{
		using dispatch_t = void (*)(job_t*, worker_t&);

		dispatch_t dispatch_fun = nullptr;

		// Original priority of this job. try_remove does not report the priority, so a job that
		// re-adds itself stores its own.
		uint32_t priority = uint32_t(joblet_priority_t::normal);

		uint32_t num_slices_left = 0;
		uint32_t output = 0;
	};

	struct worker_t
	{
		tree_t& tree;
		thread_context_t& context;
	};

	// Fixed synthetic workload.
	uint32_t compute(uint32_t value)
	{
		uint32_t result = value;

		for (uint32_t iteration = 0; iteration < 256; ++iteration)
			result = (result * 1664525) + 1013904223;

		return result;
	}

	std::atomic<bool> g_stop_stream{ false };
	std::atomic<uint32_t> g_num_live_streams{ 0 };
	std::atomic<uint32_t> g_num_low_jobs_left{ 0 };

	std::atomic<uint64_t> g_num_stream_jobs_run{ 0 };
	std::atomic<uint32_t> g_num_background_jobs_run{ 0 };
	std::atomic<uint32_t> g_num_long_job_slices_run{ 0 };
	std::atomic<uint32_t> g_num_long_job_yields{ 0 };

	// High-priority job that adds itself back to keep the stream full until g_stop_stream is true.
	void run_stream_job(job_t* job, worker_t& worker)
	{
		job->output = compute(job->output);

		g_num_stream_jobs_run.fetch_add(1, std::memory_order_relaxed);

		if (g_stop_stream.load(std::memory_order_relaxed))
		{
			g_num_live_streams.fetch_sub(1, std::memory_order_release);
			return;
		}

		worker.tree.add(worker.context, *job, job->priority);
	}

	void run_background_job(job_t* job, worker_t&)
	{
		job->output = compute(job->output);

		g_num_background_jobs_run.fetch_add(1, std::memory_order_relaxed);
		g_num_low_jobs_left.fetch_sub(1, std::memory_order_release);
	}

	// Sliced job that yields when higher-priority work waits. It checks against its original
	// priority even when a boost raised it for this dispatch.
	void run_long_job(job_t* job, worker_t& worker)
	{
		while (true)
		{
			job->output = compute(job->output);
			--job->num_slices_left;

			g_num_long_job_slices_run.fetch_add(1, std::memory_order_relaxed);

			if (job->num_slices_left == 0)
			{
				g_num_low_jobs_left.fetch_sub(1, std::memory_order_release);
				return;
			}

			// Cheap best-effort check of higher-priority root masks.
			if (worker.tree.contains_below(job->priority))
			{
				g_num_long_job_yields.fetch_add(1, std::memory_order_relaxed);

				worker.tree.add(worker.context, *job, job->priority);
				return;
			}
		}
	}

	void worker_main(tree_t& tree, thread_context_t& context, const std::atomic<bool>& is_running)
	{
		worker_t worker{ tree, context };

		// Busy-loop because the stream saturates all workers throughout both runs.
		while (is_running.load(std::memory_order_relaxed))
		{
			if (joblet_t* joblet = tree.try_remove(context))
			{
				job_t* job = static_cast<job_t*>(joblet);
				job->dispatch_fun(job, worker);
			}
		}

		// Flush cached free entries before the main thread reads tree stats.
		context.flush();
	}

	// Heartbeat thread: periodically raises starved joblets one priority level.
	void heartbeat_main(tree_t& tree, const std::atomic<bool>& is_running, uint64_t& out_num_boosted, uint32_t& out_num_ticks)
	{
		boost_context_t boost_context(tree);

		uint64_t num_boosted = 0;
		uint32_t num_ticks = 0;

		while (is_running.load(std::memory_order_relaxed))
		{
			// Boost only priorities that sit below active higher-priority work.
			num_boosted += tree.boost_n(boost_context, k_num_boosted_per_tick);
			++num_ticks;

			std::this_thread::sleep_for(k_heartbeat_period);
		}

		out_num_boosted = num_boosted;
		out_num_ticks = num_ticks;
	}
}

int main()
{
	// One subtree per worker. Neither main nor the heartbeat thread needs a subtree.
	const uint32_t num_hardware_threads = std::max(std::thread::hardware_concurrency(), 2u);
	const uint32_t num_workers = std::min(num_hardware_threads - 1, 4u);

	tree_t tree(num_workers);

	if (!tree.is_valid())
	{
		printf("failed to build the tree\n");
		return 1;
	}

	std::vector<thread_context_t> contexts(num_workers);

	for (uint32_t worker_index = 0; worker_index < num_workers; ++worker_index)
	{
		if (!contexts[worker_index].initialize(tree, worker_index))
		{
			printf("failed to register worker %u with the tree\n", worker_index);
			return 1;
		}
	}

	// Four streams per worker ensure high-priority work always remains in the tree.
	const uint32_t num_streams = 4 * num_workers;

	std::vector<job_t> stream_jobs(num_streams);
	std::vector<job_t> background_jobs(k_num_background_jobs);
	job_t long_job;

	for (uint32_t job_index = 0; job_index < num_streams; ++job_index)
	{
		stream_jobs[job_index].dispatch_fun = &run_stream_job;
		stream_jobs[job_index].priority = uint32_t(joblet_priority_t::high);
		stream_jobs[job_index].output = job_index;
	}

	for (uint32_t job_index = 0; job_index < k_num_background_jobs; ++job_index)
	{
		background_jobs[job_index].dispatch_fun = &run_background_job;
		background_jobs[job_index].priority = uint32_t(joblet_priority_t::low);
		background_jobs[job_index].output = job_index;
	}

	long_job.dispatch_fun = &run_long_job;
	long_job.priority = uint32_t(joblet_priority_t::low);
	long_job.num_slices_left = k_num_long_job_slices;

	// Seed all work across worker subtrees before the worker threads start.
	g_num_low_jobs_left.store(k_num_background_jobs + 1, std::memory_order_relaxed);

	for (uint32_t job_index = 0; job_index < k_num_background_jobs; ++job_index)
		tree.add(contexts[job_index % num_workers], background_jobs[job_index], background_jobs[job_index].priority);

	tree.add(contexts[0], long_job, long_job.priority);

	g_num_live_streams.store(num_streams, std::memory_order_relaxed);

	for (uint32_t job_index = 0; job_index < num_streams; ++job_index)
		tree.add(contexts[job_index % num_workers], stream_jobs[job_index], stream_jobs[job_index].priority);

	std::atomic<bool> workers_running{ true };
	std::vector<std::thread> workers;
	workers.reserve(num_workers);

	for (uint32_t worker_index = 0; worker_index < num_workers; ++worker_index)
		workers.emplace_back(worker_main, std::ref(tree), std::ref(contexts[worker_index]), std::cref(workers_running));

	// Phase 1: run without a heartbeat and confirm that low-priority work stays starved.
	std::this_thread::sleep_for(k_starvation_window);

	const uint64_t num_stream_jobs_run_starved = g_num_stream_jobs_run.load(std::memory_order_relaxed);
	const uint32_t num_low_jobs_left_starved = g_num_low_jobs_left.load(std::memory_order_acquire);

	// Phase 2: start the heartbeat and wait until all low-priority work completes.
	std::atomic<bool> heartbeat_running{ true };
	uint64_t num_boosted = 0;
	uint32_t num_ticks = 0;

	std::thread heartbeat(heartbeat_main, std::ref(tree), std::cref(heartbeat_running), std::ref(num_boosted), std::ref(num_ticks));

	const std::chrono::steady_clock::time_point boost_begin = std::chrono::steady_clock::now();
	bool timed_out = false;

	while (g_num_low_jobs_left.load(std::memory_order_acquire) != 0)
	{
		if (std::chrono::steady_clock::now() - boost_begin > k_timeout)
		{
			timed_out = true;
			break;
		}

		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}

	const std::chrono::steady_clock::time_point boost_end = std::chrono::steady_clock::now();
	const double boost_ms = std::chrono::duration<double, std::milli>(boost_end - boost_begin).count();

	// Stop the streams first, then the heartbeat, then drain any leftover low work before exit.
	g_stop_stream.store(true, std::memory_order_relaxed);

	while (g_num_live_streams.load(std::memory_order_acquire) != 0)
		std::this_thread::sleep_for(std::chrono::milliseconds(1));

	heartbeat_running.store(false, std::memory_order_relaxed);
	heartbeat.join();

	while (g_num_low_jobs_left.load(std::memory_order_acquire) != 0)
		std::this_thread::sleep_for(std::chrono::milliseconds(1));

	workers_running.store(false, std::memory_order_relaxed);

	for (std::thread& worker : workers)
		worker.join();

	const tree_stats_t stats = tree.get_stats();

	printf("%u workers, %u streams of high priority work\n", num_workers, num_streams);
	printf("no heartbeat, %lld ms: %llu stream jobs run, %u of %u low jobs left\n",
		static_cast<long long>(k_starvation_window.count()),
		static_cast<unsigned long long>(num_stream_jobs_run_starved),
		num_low_jobs_left_starved, k_num_background_jobs + 1);
	printf("heartbeat: low work done in %.1f ms, %u ticks, %llu joblets raised\n",
		boost_ms, num_ticks, static_cast<unsigned long long>(num_boosted));
	printf("long job: %u slices run, %u yields\n",
		g_num_long_job_slices_run.load(std::memory_order_relaxed),
		g_num_long_job_yields.load(std::memory_order_relaxed));
	printf("stream jobs run in total: %llu\n",
		static_cast<unsigned long long>(g_num_stream_jobs_run.load(std::memory_order_relaxed)));
	printf("tree holds %u joblets at the end\n", stats.num_total_joblets);

	const bool success = num_low_jobs_left_starved == k_num_background_jobs + 1
		&& !timed_out
		&& g_num_background_jobs_run.load(std::memory_order_relaxed) == k_num_background_jobs
		&& g_num_long_job_slices_run.load(std::memory_order_relaxed) == k_num_long_job_slices
		&& num_boosted != 0
		&& stats.num_total_joblets == 0;

	if (!success)
	{
		printf("FAILED\n");
		return 1;
	}

	printf("OK\n");
	return 0;
}
