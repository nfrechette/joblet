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

// Multi-phase frame scheduler with automatic look-ahead and a render share.
//
// Each frame runs three phases: pre-physics, physics, and post-physics. Jobs add work for later
// phases, and idle workers pick up future-phase work once the current phase runs dry.
//
// Rather than add phase logic to the tree, the caller maps each phase onto dedicated priorities:
//
//   realtime, high, pre_hi, pre_n, phys_hi, phys_n, post_hi, post_n, render, low
//
// When a phase completes, its priority slots are empty, so the next phase becomes the highest
// active priority automatically. Render jobs sit below the phases and receive a periodic share
// through a masked try_remove on a dedicated context.
//
// See examples/README.md and docs/benchmarks/priorities.md ("A frame in phases").

#include <joblet/joblet_tree.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

using namespace joblet;

namespace
{
	//////////////////////////////////////////////////////////////////////////
	// Phase-to-priority map.

	constexpr uint32_t k_num_phases = 3;

	enum class phase_t : uint32_t { pre_physics, physics, post_physics };
	enum class tier_t : uint32_t { high, normal };

	constexpr uint32_t k_realtime_priority = 0;
	constexpr uint32_t k_high_priority = k_realtime_priority + 1;
	constexpr uint32_t k_first_phase_priority = k_high_priority + 1;
	constexpr uint32_t k_render_priority = k_first_phase_priority + (k_num_phases * 2);
	constexpr uint32_t k_low_priority = k_render_priority + 1;
	constexpr uint32_t k_num_priorities = k_low_priority + 1;

	// joblet_tree_t supports at most 15 priorities (up to 5 two-tier phases plus global priorities).
	static_assert(k_num_priorities <= 15);

	using tree_t = joblet_tree_t<k_num_priorities>;
	using thread_context_t = tree_t::thread_context_t;
	using tree_stats_t = tree_t::tree_stats_t;

	constexpr uint32_t phase_priority(uint32_t phase, tier_t tier)
	{
		return k_first_phase_priority + (phase * 2) + uint32_t(tier);
	}

	static_assert(phase_priority(uint32_t(phase_t::pre_physics), tier_t::high) == 2);
	static_assert(phase_priority(uint32_t(phase_t::post_physics), tier_t::normal) == 7);

	// Exclude completed phases from the priority mask so try_remove skips their empty root masks.
	// Keep all future phases in the mask so workers can look ahead and never strand early follow-ups.
	constexpr uint32_t live_priority_mask(uint32_t phase)
	{
		const uint32_t all_priorities_mask = (1U << k_num_priorities) - 1;
		const uint32_t first_live_priority = phase_priority(phase, tier_t::high);
		const uint32_t complete_phases_mask = ((1U << first_live_priority) - 1) & ~((1U << k_first_phase_priority) - 1);

		return all_priorities_mask & ~complete_phases_mask;
	}

	static_assert(live_priority_mask(uint32_t(phase_t::pre_physics)) == 0b1111111111);
	static_assert(live_priority_mask(uint32_t(phase_t::physics)) == 0b1111110011);
	static_assert(live_priority_mask(uint32_t(phase_t::post_physics)) == 0b1111000011);

	constexpr uint32_t k_render_priority_mask = 1U << k_render_priority;

	// Monotonic phase IDs let add_phase_job clamp each job to at least the current phase.
	constexpr uint32_t make_phase_id(uint32_t frame, phase_t phase)
	{
		return (frame * k_num_phases) + uint32_t(phase);
	}

	constexpr uint32_t frame_of(uint32_t phase_id) { return phase_id / k_num_phases; }
	constexpr uint32_t phase_of(uint32_t phase_id) { return phase_id % k_num_phases; }

	//////////////////////////////////////////////////////////////////////////
	// Workload parameters.

	constexpr uint32_t k_num_frames = 60;
	constexpr uint32_t k_num_pre_jobs_per_frame = 64;
	constexpr uint32_t k_num_render_jobs_per_frame = 8;

	// One post-physics job in 8 spawns a pre-physics job for the next frame.
	constexpr uint32_t k_next_frame_job_period = 8;
	constexpr uint32_t k_num_next_frame_jobs_per_frame = k_num_pre_jobs_per_frame / k_next_frame_job_period;

	// Cap queued render jobs so render submission cannot fill the tree faster than its share drains.
	constexpr uint32_t k_render_budget = 16;

	// Probe render work once every 8 removals so render makes steady progress during busy phases.
	constexpr uint32_t k_render_share_period = 8;

	struct scheduler_t;
	struct worker_t;

	// Align to k_false_sharing_size because jobs cross threads.
	struct alignas(k_false_sharing_size) job_t : joblet_t
	{
		using dispatch_t = void (*)(job_t*, scheduler_t&, worker_t&);

		dispatch_t dispatch_fun = nullptr;

		uint32_t phase_id = 0;
		tier_t tier = tier_t::normal;

		job_t* follow_up = nullptr;

		// Recorded at execution time for end-of-run verification.
		uint32_t ran_in_phase_id = 0;
		bool has_run = false;

		uint32_t input = 0;
		uint32_t output = 0;
		uint32_t num_iterations = 256;
	};

	// Each worker keeps two contexts on its own subtree. Because one context shares its descent bias
	// across priorities, a separate render_context prevents phase removals from bias skew on render.
	struct alignas(k_false_sharing_size) worker_t
	{
		thread_context_t context;
		thread_context_t render_context;

		uint32_t num_removals = 0;
		uint32_t num_render_shares = 0;
	};

	// Caller-side phase tracker that wraps the tree, per-phase counts, and next-frame queue.
	struct scheduler_t
	{
		explicit scheduler_t(tree_t& tree_to_use) : tree(tree_to_use) {}

		tree_t& tree;

		alignas(k_false_sharing_size) std::atomic<uint32_t> current_phase_id{ 0 };

		// Incomplete jobs per phase in the current frame. Once a phase count reaches zero, no active
		// job can add more work to that phase.
		alignas(k_false_sharing_size) std::atomic<uint32_t> num_outstanding[k_num_phases] = {};

		alignas(k_false_sharing_size) std::atomic<uint32_t> num_render_jobs_in_tree{ 0 };

		// Holds next-frame jobs until the current frame finishes.
		std::mutex next_frame_mutex;
		std::vector<job_t*> next_frame_jobs;

		void add_phase_job(worker_t& worker, job_t& job, uint32_t phase_id)
		{
			// Acquire ensures we observe at least the frame that spawned this job.
			const uint32_t current_id = current_phase_id.load(std::memory_order_acquire);
			job.phase_id = std::max(phase_id, current_id);

			// Defer next-frame jobs so next-frame pre-physics does not preempt current-frame
			// post-physics. Every job of the current frame finishes before the next frame starts.
			if (frame_of(job.phase_id) != frame_of(current_id))
			{
				std::lock_guard<std::mutex> lock(next_frame_mutex);
				next_frame_jobs.push_back(&job);
				return;
			}

			// Increment before tree.add so num_outstanding cannot reach zero early.
			const uint32_t phase = phase_of(job.phase_id);
			num_outstanding[phase].fetch_add(1, std::memory_order_relaxed);

			tree.add(worker.context, job, phase_priority(phase, job.tier));
		}

		// Use render_context so render work keeps its own entries and descent bias.
		void add_render_job(worker_t& worker, job_t& job)
		{
			num_render_jobs_in_tree.fetch_add(1, std::memory_order_relaxed);
			tree.add(worker.render_context, job, k_render_priority);
		}

		// Call after a job finishes all follow-up adds.
		void complete_phase_job(const job_t& job)
		{
			num_outstanding[phase_of(job.phase_id)].fetch_sub(1, std::memory_order_release);
		}

		bool run_one(worker_t& worker)
		{
			joblet_t* joblet = nullptr;

			// Periodic render share: probe render priority first on 1 in k_render_share_period calls.
			if (++worker.num_removals % k_render_share_period == 0)
			{
				joblet = tree.try_remove(worker.render_context, k_render_priority_mask);
				worker.num_render_shares += joblet != nullptr ? 1 : 0;
			}

			// Scan only live priorities to skip empty completed phases.
			if (joblet == nullptr)
			{
				const uint32_t current_id = current_phase_id.load(std::memory_order_relaxed);
				joblet = tree.try_remove(worker.context, live_priority_mask(phase_of(current_id)));
			}

			// Fall back to default try_remove after masked misses. A masked call stops on a stale local
			// subtree bit (which render_context can leave), whereas default try_remove scans the root
			// and preserves the miss guarantee needed if workers park.
			if (joblet == nullptr)
				joblet = tree.try_remove(worker.context);

			if (joblet == nullptr)
				return false;

			job_t* job = static_cast<job_t*>(joblet);
			job->dispatch_fun(job, *this, worker);
			return true;
		}
	};

	// Fixed synthetic workload.
	uint32_t compute(uint32_t value, uint32_t num_iterations)
	{
		uint32_t result = value;

		for (uint32_t iteration = 0; iteration < num_iterations; ++iteration)
			result = (result * 1664525) + 1013904223;

		return result;
	}

	void record_run(job_t* job, scheduler_t& scheduler)
	{
		job->ran_in_phase_id = scheduler.current_phase_id.load(std::memory_order_relaxed);
		job->has_run = true;
		job->output = compute(job->input, job->num_iterations);
	}

	void run_pre_or_physics_job(job_t* job, scheduler_t& scheduler, worker_t& worker)
	{
		record_run(job, scheduler);

		job->follow_up->input = job->output;
		scheduler.add_phase_job(worker, *job->follow_up, job->phase_id + 1);

		scheduler.complete_phase_job(*job);
	}

	void run_post_job(job_t* job, scheduler_t& scheduler, worker_t& worker)
	{
		record_run(job, scheduler);

		if (job->follow_up != nullptr)
		{
			job->follow_up->input = job->output;
			scheduler.add_phase_job(worker, *job->follow_up, make_phase_id(frame_of(job->phase_id) + 1, phase_t::pre_physics));
		}

		scheduler.complete_phase_job(*job);
	}

	void run_render_job(job_t* job, scheduler_t& scheduler, worker_t&)
	{
		record_run(job, scheduler);
		scheduler.num_render_jobs_in_tree.fetch_sub(1, std::memory_order_relaxed);
	}

	struct frame_jobs_t
	{
		job_t pre[k_num_pre_jobs_per_frame];
		job_t physics[k_num_pre_jobs_per_frame];
		job_t post[k_num_pre_jobs_per_frame];

		job_t next_frame_pre[k_num_next_frame_jobs_per_frame];
		job_t next_frame_physics[k_num_next_frame_jobs_per_frame];
		job_t next_frame_post[k_num_next_frame_jobs_per_frame];

		job_t render[k_num_render_jobs_per_frame];
	};

	void link_frame(frame_jobs_t& jobs, frame_jobs_t* next_jobs)
	{
		for (uint32_t index = 0; index < k_num_pre_jobs_per_frame; ++index)
		{
			const tier_t tier = (index % 2) == 0 ? tier_t::high : tier_t::normal;

			jobs.pre[index].dispatch_fun = &run_pre_or_physics_job;
			jobs.pre[index].follow_up = &jobs.physics[index];
			jobs.pre[index].tier = tier;
			jobs.pre[index].input = index;

			// Occasional heavier jobs create a phase tail so idle workers execute physics jobs early.
			jobs.pre[index].num_iterations = (index % 16) == 0 ? 256 * 32 : 256;

			jobs.physics[index].dispatch_fun = &run_pre_or_physics_job;
			jobs.physics[index].follow_up = &jobs.post[index];
			jobs.physics[index].tier = tier;

			jobs.post[index].dispatch_fun = &run_post_job;
			jobs.post[index].tier = tier;

			if (next_jobs != nullptr && (index % k_next_frame_job_period) == 0)
				jobs.post[index].follow_up = &next_jobs->next_frame_pre[index / k_next_frame_job_period];
		}

		for (uint32_t index = 0; index < k_num_next_frame_jobs_per_frame; ++index)
		{
			jobs.next_frame_pre[index].dispatch_fun = &run_pre_or_physics_job;
			jobs.next_frame_pre[index].follow_up = &jobs.next_frame_physics[index];
			jobs.next_frame_pre[index].tier = tier_t::high;

			jobs.next_frame_physics[index].dispatch_fun = &run_pre_or_physics_job;
			jobs.next_frame_physics[index].follow_up = &jobs.next_frame_post[index];
			jobs.next_frame_physics[index].tier = tier_t::high;

			jobs.next_frame_post[index].dispatch_fun = &run_post_job;
			jobs.next_frame_post[index].tier = tier_t::high;
		}

		for (uint32_t index = 0; index < k_num_render_jobs_per_frame; ++index)
		{
			jobs.render[index].dispatch_fun = &run_render_job;
			jobs.render[index].input = index;
		}
	}
}

int main()
{
	// One subtree per thread, including the frame thread.
	const uint32_t num_hardware_threads = std::max(std::thread::hardware_concurrency(), 2u);
	const uint32_t num_workers = std::min(num_hardware_threads - 1, tree_t::k_max_subtrees - 1);
	const uint32_t num_threads = num_workers + 1;

	tree_t tree(num_threads);

	if (!tree.is_valid())
	{
		printf("failed to build the tree\n");
		return 1;
	}

	// Bind both contexts of each thread to the same subtree.
	std::vector<worker_t> workers(num_threads);

	for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
	{
		if (!workers[thread_index].context.initialize(tree, thread_index) || !workers[thread_index].render_context.initialize(tree, thread_index))
		{
			printf("failed to register thread %u with the tree\n", thread_index);
			return 1;
		}
	}

	worker_t& frame_worker = workers[num_workers];

	std::vector<std::unique_ptr<frame_jobs_t>> frames(k_num_frames);

	for (std::unique_ptr<frame_jobs_t>& frame : frames)
		frame = std::make_unique<frame_jobs_t>();

	for (uint32_t frame_index = 0; frame_index < k_num_frames; ++frame_index)
		link_frame(*frames[frame_index], frame_index + 1 < k_num_frames ? frames[frame_index + 1].get() : nullptr);

	scheduler_t scheduler(tree);

	// Workers yield on misses here to keep this example concise. See event_count_workers for sleep.
	std::atomic<bool> is_running{ true };
	std::vector<std::thread> threads;
	threads.reserve(num_workers);

	for (uint32_t worker_index = 0; worker_index < num_workers; ++worker_index)
	{
		threads.emplace_back([&scheduler, &is_running, &worker = workers[worker_index]]
			{
				while (is_running.load(std::memory_order_relaxed))
				{
					if (!scheduler.run_one(worker))
						std::this_thread::yield();
				}
			});
	}

	std::vector<job_t*> render_backlog;
	render_backlog.reserve(k_num_frames * k_num_render_jobs_per_frame);
	size_t num_render_jobs_added = 0;

	const auto add_render_jobs = [&]
		{
			while (num_render_jobs_added < render_backlog.size()
				&& scheduler.num_render_jobs_in_tree.load(std::memory_order_relaxed) < k_render_budget)
			{
				scheduler.add_render_job(frame_worker, *render_backlog[num_render_jobs_added]);
				++num_render_jobs_added;
			}
		};

	for (uint32_t frame_index = 0; frame_index < k_num_frames; ++frame_index)
	{
		frame_jobs_t& jobs = *frames[frame_index];

		for (uint32_t phase = 0; phase < k_num_phases; ++phase)
		{
			// Advance the current phase. Earlier priorities are empty, so this phase is now highest.
			scheduler.current_phase_id.store(make_phase_id(frame_index, phase_t(phase)), std::memory_order_release);

			if (phase == uint32_t(phase_t::pre_physics))
			{
				// Drain jobs deferred by the previous frame. All previous-frame jobs have completed.
				std::vector<job_t*> held_jobs;
				held_jobs.swap(scheduler.next_frame_jobs);

				for (job_t* job : held_jobs)
					scheduler.add_phase_job(frame_worker, *job, job->phase_id);

				for (job_t& job : jobs.pre)
					scheduler.add_phase_job(frame_worker, job, 0);

				for (job_t& job : jobs.render)
					render_backlog.push_back(&job);
			}

			// Help execute work until this phase completes, and top up render work within budget.
			while (scheduler.num_outstanding[phase].load(std::memory_order_acquire) != 0)
			{
				add_render_jobs();
				scheduler.run_one(frame_worker);
			}
		}
	}

	is_running.store(false, std::memory_order_relaxed);

	for (std::thread& thread : threads)
		thread.join();

	// Drain any render jobs that remain after the workers join.
	while (num_render_jobs_added < render_backlog.size() || scheduler.num_render_jobs_in_tree.load(std::memory_order_relaxed) != 0)
	{
		add_render_jobs();
		scheduler.run_one(frame_worker);
	}

	for (worker_t& worker : workers)
	{
		worker.context.flush();
		worker.render_context.flush();
	}

	// Verify every phase job ran once and never after its phase (early execution is allowed).
	uint32_t num_phase_jobs = 0;
	uint32_t num_phase_jobs_run = 0;
	uint32_t num_phase_jobs_late = 0;
	uint32_t num_phase_jobs_early = 0;
	uint32_t num_render_jobs_run = 0;

	const auto check_phase_job = [&](const job_t& job)
		{
			++num_phase_jobs;
			num_phase_jobs_run += job.has_run ? 1 : 0;
			num_phase_jobs_late += job.ran_in_phase_id > job.phase_id ? 1 : 0;
			num_phase_jobs_early += job.ran_in_phase_id < job.phase_id ? 1 : 0;
		};

	for (uint32_t frame_index = 0; frame_index < k_num_frames; ++frame_index)
	{
		const frame_jobs_t& jobs = *frames[frame_index];

		for (uint32_t index = 0; index < k_num_pre_jobs_per_frame; ++index)
		{
			check_phase_job(jobs.pre[index]);
			check_phase_job(jobs.physics[index]);
			check_phase_job(jobs.post[index]);
		}

		if (frame_index != 0)
		{
			for (uint32_t index = 0; index < k_num_next_frame_jobs_per_frame; ++index)
			{
				check_phase_job(jobs.next_frame_pre[index]);
				check_phase_job(jobs.next_frame_physics[index]);
				check_phase_job(jobs.next_frame_post[index]);
			}
		}

		for (const job_t& job : jobs.render)
			num_render_jobs_run += job.has_run ? 1 : 0;
	}

	uint32_t num_render_shares = 0;
	for (const worker_t& worker : workers)
		num_render_shares += worker.num_render_shares;

	const tree_stats_t stats = tree.get_stats();
	const uint32_t num_render_jobs = k_num_frames * k_num_render_jobs_per_frame;

	printf("%u workers plus the frame thread, %u priorities for %u phases\n", num_workers, k_num_priorities, k_num_phases);
	printf("phase jobs run: %u of %u, %u ahead of their phase, %u after it\n", num_phase_jobs_run, num_phase_jobs, num_phase_jobs_early, num_phase_jobs_late);
	printf("render jobs run: %u of %u, %u of them through the render share\n", num_render_jobs_run, num_render_jobs, num_render_shares);
	printf("tree holds %u joblets at the end\n", stats.num_total_joblets);

	const bool success = num_phase_jobs_run == num_phase_jobs
		&& num_phase_jobs_late == 0
		&& num_render_jobs_run == num_render_jobs
		&& scheduler.next_frame_jobs.empty()
		&& stats.num_total_joblets == 0;

	if (!success)
	{
		printf("FAILED\n");
		return 1;
	}

	printf("OK\n");
	return 0;
}
