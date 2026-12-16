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

// Comparison benchmarks against tbb::concurrent_queue policies inside this harness so batch size,
// timers, and worker threads match the joblet suite. Compiles out unless JOBLET_BENCH_COMPARE_TBB
// is defined via make.py -compare_tbb.
//
// Unlike oneTBB's task scheduler (bench_tbb_task.cpp), queues can be driven by worker_team_t
// directly, so every joblet add, remove, scaling, priority, and fairness benchmark has a 1:1
// counterpart here.
//
// See bench_tbb_utils.h for the four queue policies (shared, per_thread, per_priority, masked).
// Only shared_queue_t is a standard oneTBB pattern (also used by Work Contracts' TBB baseline);
// the other three add locality, strict priority, and a bit mask index on top of concurrent_queue.
// Dispatch uses the same bench_joblet_t function pointer on both sides wherever joblet includes it.

#if defined(JOBLET_BENCH_COMPARE_TBB)

#include "bench_mpsc_workload.h"
#include "bench_tbb_utils.h"
#include "bench_utils.h"

#include <cstdint>
#include <memory>
#include <type_traits>
#include <vector>

using namespace joblet;
using namespace joblet_bench;

// Matches the retry drain budget in bench_scaling.cpp and bench_work_contract.cpp.
static constexpr uint32_t k_max_drain_attempts = 64;

// Matches bench_scaling.cpp joblet counts and contention weights. The single-item drained set acts
// as a control: a queue does not tear down an index when empty, whereas joblet clears masks.
static constexpr uint32_t k_working_set_per_thread = 64;
static constexpr uint32_t k_matched_working_set_per_thread = 1024;
static constexpr uint32_t k_drained_working_set_per_thread = 1;
static constexpr int64_t k_weights[] = { 0, 64, 256 };

// Matches bench_fairness.cpp.
static constexpr uint32_t k_population_per_thread = 1024;
static constexpr uint32_t k_max_inflight = 64;

// Matches bench_priority.cpp background population.
static constexpr uint32_t k_load_per_thread = 64;

namespace
{
	// Queue count for single-thread microbenchmarks. A single queue would make per-thread empty
	// scans trivial; a full performance-core count reflects the real poll cost of an idle worker.
	// Local hits are unaffected because each thread checks its home queue first.
	uint32_t num_micro_queues()
	{
		return num_performance_cores();
	}

	// True for queue policies that store priorities separately.
	template<typename queue_policy_t>
	constexpr bool has_priorities()
	{
		return std::is_same_v<queue_policy_t, per_priority_queue_t> ||
			std::is_same_v<queue_policy_t, masked_priority_queue_t>;
	}

	// Pops, dispatches, spins, and pushes back until the window deadline, as in bench_scaling.cpp.
	// Set has_payload to true for payload rows (see spin_job).
	template<typename queue_policy_t, bool has_payload = false>
	uint64_t run_window(queue_policy_t& queues, uint32_t thread_index, const worker_team_t& team, uint32_t weight)
	{
		const bench_clock_t::time_point deadline = team.deadline();
		uint64_t num_ops = 0;

		do
		{
			for (uint32_t op_index = 0; op_index < k_ops_per_deadline_check; ++op_index)
			{
				bench_joblet_t* joblet = nullptr;

				for (uint32_t attempt = 0; joblet == nullptr; ++attempt)
				{
					if (attempt >= k_max_starvation_attempts) [[unlikely]]
						return k_starved;

					joblet = to_bench_joblet<bench_joblet_t>(queues.try_pop(thread_index));
				}

				joblet->dispatch();

				spin_job<has_payload>(weight);

				// Push to this thread's home queue so work migrates to the active consumer, as in joblet.
				queues.push(thread_index, joblet_priority_t::normal, joblet);
				++num_ops;
			}
		} while (bench_clock_t::now() < deadline);

		return num_ops;
	}

	// Measures per-batch latency over k_latency_batch_size operations, as in bench_scaling.cpp.
	// Batches amortize clock tick and read overhead (see latency_histogram_t).
	template<typename queue_policy_t>
	uint64_t run_latency_window(queue_policy_t& queues, uint32_t thread_index, const worker_team_t& team,
		uint32_t weight, latency_histogram_t& histogram)
	{
		const bench_clock_t::time_point deadline = team.deadline();
		uint64_t num_ops = 0;

		bench_clock_t::time_point batch_start = bench_clock_t::now();

		do
		{
			for (uint32_t op_index = 0; op_index < k_latency_batch_size; ++op_index)
			{
				bench_joblet_t* joblet = nullptr;

				for (uint32_t attempt = 0; joblet == nullptr; ++attempt)
				{
					if (attempt >= k_max_starvation_attempts) [[unlikely]]
						return k_starved;

					joblet = to_bench_joblet<bench_joblet_t>(queues.try_pop(thread_index));
				}

				joblet->dispatch();

				spin(weight);

				queues.push(thread_index, joblet_priority_t::normal, joblet);
			}

			const bench_clock_t::time_point batch_end = bench_clock_t::now();

			// Record mean nanoseconds per operation over the batch.
			const double batch_ns = elapsed_seconds(batch_start, batch_end) * 1.0e9;
			histogram.add(batch_ns / double(k_latency_batch_size));

			num_ops += k_latency_batch_size;
			batch_start = batch_end;
		} while (batch_start < deadline);

		return num_ops;
	}

	// Runs a mixed-priority window and records the longest consecutive pop miss streak, as in
	// bench_priority.cpp.
	template<typename queue_policy_t>
	uint64_t run_mixed_window(queue_policy_t& queues, uint32_t thread_index, const worker_team_t& team,
		const priority_mix_t& mix, uint32_t& random_state, uint32_t& out_max_retries)
	{
		const bench_clock_t::time_point deadline = team.deadline();
		uint64_t num_ops = 0;

		// Track locally and write once at window end to avoid cache-line contention across threads.
		uint32_t max_retries = 0;

		do
		{
			for (uint32_t op_index = 0; op_index < k_ops_per_deadline_check; ++op_index)
			{
				bench_joblet_t* joblet = nullptr;
				uint32_t attempt = 0;

				for (; joblet == nullptr; ++attempt)
				{
					if (attempt >= k_mixed_starvation_attempts) [[unlikely]]
						return k_starved;

					joblet = to_bench_joblet<bench_joblet_t>(queues.try_pop(thread_index));
				}

				max_retries = std::max(max_retries, attempt - 1);

				joblet->dispatch();

				// Draw a fresh priority per push so lower priorities keep circulation in the mix.
				queues.push(thread_index, draw_priority(mix, random_state), joblet);
				++num_ops;
			}
		} while (bench_clock_t::now() < deadline);

		out_max_retries = std::max(out_max_retries, max_retries);

		return num_ops;
	}

	// Background loader loop for bm_tbb_q_priority_latency. Keeps other cores active on low-priority
	// work while the prober injects higher-priority probes.
	template<typename queue_policy_t>
	uint64_t run_load_window(queue_policy_t& queues, uint32_t thread_index, const worker_team_t& team,
		const probe_joblet_t& probe)
	{
		const bench_clock_t::time_point deadline = team.deadline();
		uint64_t num_ops = 0;

		do
		{
			for (uint32_t op_index = 0; op_index < k_ops_per_deadline_check; ++op_index)
			{
				bench_joblet_t* joblet = to_bench_joblet<bench_joblet_t>(queues.try_pop(thread_index));

				// Misses are ignored here because loaders run until the deadline.
				if (joblet == nullptr) [[unlikely]]
					continue;

				joblet->dispatch();

				// Do not re-push the probe; the prober owns and re-issues it.
				if (joblet != static_cast<const bench_joblet_t*>(&probe)) [[likely]]
					queues.push(thread_index, joblet_priority_t::low, joblet);

				++num_ops;
			}
		} while (bench_clock_t::now() < deadline);

		return num_ops;
	}

	// Prober loop for bm_tbb_q_priority_latency. Pushes the probe, waits for a loader to dispatch
	// it, and records push-to-dispatch latency. Returns false if a probe times out.
	template<typename queue_policy_t>
	bool run_probe_window(queue_policy_t& queues, uint32_t thread_index, const worker_team_t& team,
		probe_joblet_t& probe, joblet_priority_t priority, latency_histogram_t& histogram)
	{
		const bench_clock_t::time_point deadline = team.deadline();
		const bench_clock_t::time_point stop_issuing = deadline - k_probe_guard;

		while (bench_clock_t::now() < stop_issuing)
		{
			probe.dispatched_ns.store(0, std::memory_order_relaxed);

			// Record timestamp before push so latency includes submission overhead.
			const int64_t issued_ns = now_ns();

			queues.push(thread_index, priority, &probe);

			int64_t dispatched_ns = 0;

			for (uint32_t spin_count = 0; ; ++spin_count)
			{
				dispatched_ns = probe.dispatched_ns.load(std::memory_order_acquire);

				if (dispatched_ns != 0)
					break;

				if ((spin_count & k_probe_clock_mask) == k_probe_clock_mask && bench_clock_t::now() > deadline)
					break;
			}

			// Stop if no loader took the probe; it stays queued and must not be pushed twice.
			if (dispatched_ns == 0) [[unlikely]]
				return false;

			histogram.add(double(dispatched_ns - issued_ns));
		}

		return true;
	}
}

//////////////////////////////////////////////////////////////////////////

// Measures single-thread batch push without pop, as the counterpart to bm_add and bm_wc_set.
template<typename queue_policy_t>
static void bm_tbb_q_push(benchmark::State& state)
{
	const joblet_priority_t priority = joblet_priority_t(state.range(0));

	worker_team_t team(1);
	joblet_pool_t<compact_joblet_t> pool(1, k_batch_size);
	bench_accumulator_t accumulator;

	for (auto _ : state)
	{
		queue_policy_t queues(1, num_micro_queues());

		const double seconds = team.run([&](uint32_t)
			{
				compact_joblet_t* joblets = pool.thread_slice(0);

				for (uint32_t index = 0; index < k_batch_size; ++index)
					queues.push(0, priority, &joblets[index]);
			});

		state.SetIterationTime(seconds);
		accumulator.add(seconds, k_batch_size);

		// Drain outside the timer so page frees do not fall into the next iteration's setup.
		team.run([&](uint32_t)
			{
				while (queues.try_pop(0) != nullptr)
					;
			});
	}

	report_barrier_parks(state, team);
	accumulator.report(state);
}

//////////////////////////////////////////////////////////////////////////

// Measures single-thread batch pop without dispatch, as the counterpart to bm_remove_hit and
// bm_wc_select_hit. Fill runs outside the timer.
template<typename queue_policy_t>
static void bm_tbb_q_pop_hit(benchmark::State& state)
{
	const joblet_priority_t priority = joblet_priority_t(state.range(0));

	worker_team_t team(1);
	joblet_pool_t<compact_joblet_t> pool(1, k_batch_size);
	bench_accumulator_t accumulator;

	for (auto _ : state)
	{
		queue_policy_t queues(1, num_micro_queues());

		team.run([&](uint32_t)
			{
				compact_joblet_t* joblets = pool.thread_slice(0);

				for (uint32_t index = 0; index < k_batch_size; ++index)
					queues.push(0, priority, &joblets[index]);
			});

		uint64_t num_popped = 0;

		const double seconds = team.run([&](uint32_t)
			{
				uint64_t count = 0;

				while (queues.try_pop(0) != nullptr)
					++count;

				num_popped = count;
			});

		if (num_popped != k_batch_size)
			state.SkipWithError("Queue came up short, the batch was not fully drained");

		state.SetIterationTime(seconds);
		accumulator.add(seconds, num_popped);
	}

	report_barrier_parks(state, team);
	accumulator.report(state);
}

//////////////////////////////////////////////////////////////////////////

// Measures try_pop on an empty structure, as the counterpart to bm_remove_miss and
// bm_wc_execute_miss.
//
// shared_queue_t checks one queue, per_thread_queue_t scans all queues, per_priority_queue_t scans
// all queues across four priorities, and masked_priority_queue_t proves empty in four mask loads.
template<typename queue_policy_t>
static void bm_tbb_q_pop_miss(benchmark::State& state)
{
	worker_team_t team(1);
	bench_accumulator_t accumulator;

	queue_policy_t queues(1, num_micro_queues());

	for (auto _ : state)
	{
		const double seconds = team.run([&](uint32_t)
			{
				for (uint32_t index = 0; index < k_batch_size; ++index)
					benchmark::DoNotOptimize(queues.try_pop(0));
			});

		state.SetIterationTime(seconds);
		accumulator.add(seconds, k_batch_size);
	}

	report_barrier_parks(state, team);
	accumulator.report(state);
}

//////////////////////////////////////////////////////////////////////////

// Measures single-thread pop, dispatch, and push with a fixed resident count, as the counterpart
// to bm_add_remove_pair, bm_wc_pair, and bm_wc_create_pair.
//
// Unlike joblet, queues do not clear a tree mask on empty, so resident 0 and 63 should stay close.
template<typename queue_policy_t>
static void bm_tbb_q_pair(benchmark::State& state)
{
	const uint32_t num_resident = uint32_t(state.range(0));
	const uint32_t num_joblets = num_resident + 1;

	worker_team_t team(1);
	joblet_pool_t<compact_joblet_t> pool(1, num_joblets);
	bench_accumulator_t accumulator;

	for (auto _ : state)
	{
		queue_policy_t queues(1, num_micro_queues());

		team.run([&](uint32_t)
			{
				compact_joblet_t* joblets = pool.thread_slice(0);

				for (uint32_t index = 0; index < num_joblets; ++index)
					queues.push(0, joblet_priority_t::normal, &joblets[index]);
			});

		bool came_up_empty = false;

		const double seconds = team.run([&](uint32_t)
			{
				for (uint32_t index = 0; index < k_batch_size; ++index)
				{
					compact_joblet_t* joblet = to_bench_joblet<compact_joblet_t>(queues.try_pop(0));

					if (joblet == nullptr) [[unlikely]]
					{
						came_up_empty = true;
						break;
					}

					joblet->dispatch();
					queues.push(0, joblet_priority_t::normal, joblet);
				}
			});

		if (came_up_empty)
			state.SkipWithError("Queue came up empty, this is no longer measuring a pair");

		state.SetIterationTime(seconds);
		accumulator.add(seconds, k_batch_size);

		team.run([&](uint32_t)
			{
				while (queues.try_pop(0) != nullptr)
					;
			});
	}

	report_barrier_parks(state, team);
	accumulator.report(state);
}

//////////////////////////////////////////////////////////////////////////

// Measures two-thread cross-queue pop: thread 0 fills outside the timer and thread 1 drains, as
// the counterpart to bm_remove_steal. Omitted for shared_queue_t, which has no home queue.
template<typename queue_policy_t>
static void bm_tbb_q_steal(benchmark::State& state)
{
	static constexpr uint32_t k_num_threads = 2;
	static constexpr uint32_t k_producer_thread = 0;

	worker_team_t team(k_num_threads);
	joblet_pool_t<bench_joblet_t> pool(1, k_batch_size);
	bench_accumulator_t accumulator;

	queue_policy_t queues(k_num_threads, k_num_threads);

	for (auto _ : state)
	{
		team.run([&](uint32_t thread_index)
			{
				if (thread_index != k_producer_thread)
					return;

				bench_joblet_t* joblets = pool.thread_slice(0);

				for (uint32_t index = 0; index < k_batch_size; ++index)
					queues.push(thread_index, joblet_priority_t::normal, &joblets[index]);
			});

		uint64_t num_popped = 0;

		const double seconds = team.run([&](uint32_t thread_index)
			{
				if (thread_index == k_producer_thread)
					return;

				uint64_t count = 0;

				while (queues.try_pop(thread_index) != nullptr)
					++count;

				num_popped = count;
			});

		if (num_popped != k_batch_size)
			state.SkipWithError("Queue came up short, the batch was not fully drained");

		state.SetIterationTime(seconds);
		accumulator.add(seconds, num_popped);
	}

	report_barrier_parks(state, team);
	accumulator.report(state);
}

//////////////////////////////////////////////////////////////////////////

// Measures N threads that cycle per-thread joblet sets over a fixed wall-clock window, as the
// counterpart to bm_scaling_local. Set has_payload to true for payload rows (see spin_job).
template<typename queue_policy_t, bool has_payload = false>
static void run_tbb_q_scaling_local(benchmark::State& state, uint32_t num_threads, uint32_t weight, uint32_t working_set)
{
	worker_team_t team(num_threads);
	joblet_pool_t<bench_joblet_t> pool(num_threads, working_set);
	bench_accumulator_t accumulator;

	queue_policy_t queues(num_threads, num_threads);

	std::atomic<bool> starved{ false };
	std::vector<uint64_t> ops_by_thread(num_threads, 0);
	uint64_t previous_total_ops = 0;

	// Seed each thread's home queue outside the timer.
	team.run([&](uint32_t thread_index)
		{
			bench_joblet_t* joblets = pool.thread_slice(thread_index);

			for (uint32_t index = 0; index < working_set; ++index)
				queues.push(thread_index, joblet_priority_t::normal, &joblets[index]);
		});

	for (auto _ : state)
	{
		const double seconds = team.run([&](uint32_t thread_index)
			{
				const uint64_t num_ops = run_window<queue_policy_t, has_payload>(queues, thread_index, team, weight);

				if (num_ops == k_starved) [[unlikely]]
					starved.store(true, std::memory_order_relaxed);
				else
					ops_by_thread[thread_index] += num_ops;
			});

		uint64_t total_ops = 0;
		for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
			total_ops += ops_by_thread[thread_index];

		state.SetIterationTime(seconds);
		accumulator.add(seconds, total_ops - previous_total_ops);
		previous_total_ops = total_ops;
	}

	if (starved.load(std::memory_order_relaxed))
		state.SkipWithError("A thread starved, the working set is too small for this thread count");

	state.counters["thread_cv"] = coefficient_of_variation(ops_by_thread.data(), num_threads);

	report_barrier_parks(state, team);
	accumulator.report(state);
}

//////////////////////////////////////////////////////////////////////////

// Measures all performance cores over fewer queues, as the counterpart to bm_scaling_aliased.
// At one queue, per_thread_queue_t reduces to shared_queue_t and serves as a harness consistency check.
template<typename queue_policy_t>
static void bm_tbb_q_scaling_aliased(benchmark::State& state)
{
	const uint32_t num_queues = uint32_t(state.range(0));
	const uint32_t weight = uint32_t(state.range(1));
	const uint32_t working_set = uint32_t(state.range(2));
	const uint32_t num_threads = num_performance_cores();

	worker_team_t team(num_threads);
	joblet_pool_t<bench_joblet_t> pool(num_threads, working_set);
	bench_accumulator_t accumulator;

	queue_policy_t queues(num_threads, num_queues);

	std::atomic<bool> starved{ false };
	std::vector<uint64_t> ops_by_thread(num_threads, 0);
	uint64_t previous_total_ops = 0;

	team.run([&](uint32_t thread_index)
		{
			bench_joblet_t* joblets = pool.thread_slice(thread_index);

			for (uint32_t index = 0; index < working_set; ++index)
				queues.push(thread_index, joblet_priority_t::normal, &joblets[index]);
		});

	for (auto _ : state)
	{
		const double seconds = team.run([&](uint32_t thread_index)
			{
				const uint64_t num_ops = run_window(queues, thread_index, team, weight);

				if (num_ops == k_starved) [[unlikely]]
					starved.store(true, std::memory_order_relaxed);
				else
					ops_by_thread[thread_index] += num_ops;
			});

		uint64_t total_ops = 0;
		for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
			total_ops += ops_by_thread[thread_index];

		state.SetIterationTime(seconds);
		accumulator.add(seconds, total_ops - previous_total_ops);
		previous_total_ops = total_ops;
	}

	if (starved.load(std::memory_order_relaxed))
		state.SkipWithError("A thread starved, the working set is too small for this thread count");

	state.counters["thread_cv"] = coefficient_of_variation(ops_by_thread.data(), num_threads);

	report_barrier_parks(state, team);
	accumulator.report(state);
}

//////////////////////////////////////////////////////////////////////////

// Measures one producer that seeds outside the timer and N consumers that drain inside the timer,
// as the counterpart to bm_scaling_steal and bm_wc_scaling_steal.
template<typename queue_policy_t>
static void bm_tbb_q_scaling_steal(benchmark::State& state)
{
	const uint32_t num_consumers = uint32_t(state.range(0));
	const uint32_t num_threads = num_consumers + 1;
	static constexpr uint32_t k_producer_thread = 0;

	worker_team_t team(num_threads);
	joblet_pool_t<bench_joblet_t> pool(1, k_batch_size);
	bench_accumulator_t accumulator;

	queue_policy_t queues(num_threads, num_threads);

	std::vector<uint64_t> num_removed_by_thread(num_threads, 0);

	for (auto _ : state)
	{
		team.run([&](uint32_t thread_index)
			{
				if (thread_index != k_producer_thread)
					return;

				bench_joblet_t* joblets = pool.thread_slice(0);

				for (uint32_t index = 0; index < k_batch_size; ++index)
					queues.push(thread_index, joblet_priority_t::normal, &joblets[index]);
			});

		std::vector<uint64_t> num_removed_this_round(num_threads, 0);

		const double seconds = team.run([&](uint32_t thread_index)
			{
				if (thread_index == k_producer_thread)
					return;

				uint64_t count = 0;

				// Retry up to k_max_drain_attempts on empty pop so a consumer does not exit early
				// on a lost race, as in bm_scaling_steal.
				for (uint32_t attempt = 0; attempt < k_max_drain_attempts; )
				{
					bench_joblet_t* joblet = to_bench_joblet<bench_joblet_t>(queues.try_pop(thread_index));

					if (joblet != nullptr)
					{
						joblet->dispatch();
						++count;
						attempt = 0;
					}
					else
						++attempt;
				}

				num_removed_this_round[thread_index] = count;
			});

		uint64_t num_removed = 0;
		for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
		{
			num_removed += num_removed_this_round[thread_index];
			num_removed_by_thread[thread_index] += num_removed_this_round[thread_index];
		}

		state.SetIterationTime(seconds);
		accumulator.add(seconds, num_removed);

		// Drain any leftover items outside the timer before the next round.
		team.run([&](uint32_t thread_index)
			{
				if (thread_index != k_producer_thread)
					return;

				while (queues.try_pop(thread_index) != nullptr)
					;
			});
	}

	// Exclude thread 0 (the producer) so thread_cv reflects consumer balance only.
	state.counters["thread_cv"] = coefficient_of_variation(num_removed_by_thread.data() + 1, num_consumers);

	report_barrier_parks(state, team);
	accumulator.report(state);
}

//////////////////////////////////////////////////////////////////////////

// Measures one producer that pushes while N consumers pop inside the timer, as the counterpart to
// bm_scaling_stream. Uses the same shared flow control to match joblet's residency band, even
// though queues are unbounded.
template<typename queue_policy_t>
static void bm_tbb_q_scaling_stream(benchmark::State& state)
{
	const uint32_t num_consumers = uint32_t(state.range(0));
	const uint32_t weight = uint32_t(state.range(1));
	const uint32_t num_threads = num_consumers + 1;
	static constexpr uint32_t k_producer_thread = 0;

	const uint32_t num_streamed = k_stream_per_consumer * num_consumers;

	worker_team_t team(num_threads);
	joblet_pool_t<bench_joblet_t> pool(1, num_streamed);
	bench_accumulator_t accumulator;

	queue_policy_t queues(num_threads, num_threads);

	// Shared flow control counters keep this arm at the same occupancy as bm_scaling_stream.
	std::unique_ptr<padded_counter_t[]> num_removed_published(new padded_counter_t[num_threads]);

	std::atomic<bool> producer_done{ false };
	std::atomic<bool> producer_starved{ false };

	std::vector<uint64_t> num_removed_by_thread(num_threads, 0);
	std::vector<uint64_t> num_missed_by_thread(num_threads, 0);
	std::vector<uint64_t> num_removed_this_round(num_threads, 0);

	uint64_t num_stalled_adds = 0;
	uint64_t num_adds = 0;

	for (auto _ : state)
	{
		producer_done.store(false, std::memory_order_relaxed);

		for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
		{
			num_removed_published[thread_index].value.store(0, std::memory_order_relaxed);
			num_removed_this_round[thread_index] = 0;
		}

		const double seconds = team.run([&](uint32_t thread_index)
			{
				if (thread_index == k_producer_thread)
				{
					bench_joblet_t* joblets = pool.thread_slice(0);

					uint64_t num_added = 0;
					uint64_t num_removed = 0;

					for (uint32_t index = 0; index < num_streamed; ++index)
					{
						if ((num_added - num_removed) >= k_max_resident) [[unlikely]]
						{
							++num_stalled_adds;

							num_removed = wait_for_room(num_removed_published.get(), num_threads, num_added);

							if (num_removed == k_producer_stalled) [[unlikely]]
							{
								producer_starved.store(true, std::memory_order_relaxed);
								break;
							}
						}

						queues.push(thread_index, joblet_priority_t::normal, &joblets[index]);
						++num_added;
					}

					num_adds += num_added;

					producer_done.store(true, std::memory_order_release);
					return;
				}

				uint64_t count = 0;
				uint64_t num_missed = 0;

				for (uint32_t attempt = 0; attempt < k_max_drain_attempts; )
				{
					bench_joblet_t* joblet = to_bench_joblet<bench_joblet_t>(queues.try_pop(thread_index));

					if (joblet != nullptr)
					{
						joblet->dispatch();
						spin(weight);

						++count;
						attempt = 0;

						num_removed_published[thread_index].value.store(count, std::memory_order_relaxed);
					}
					else
					{
						++num_missed;

						// Count misses toward drain completion only after the producer finishes.
						if (producer_done.load(std::memory_order_acquire))
							++attempt;
					}
				}

				num_removed_this_round[thread_index] = count;
				num_missed_by_thread[thread_index] += num_missed;
			});

		if (producer_starved.load(std::memory_order_relaxed)) [[unlikely]]
		{
			state.SkipWithError("The producer never got room, the consumers are not draining");
			break;
		}

		uint64_t num_removed = 0;
		for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
		{
			num_removed += num_removed_this_round[thread_index];
			num_removed_by_thread[thread_index] += num_removed_this_round[thread_index];
		}

		state.SetIterationTime(seconds);
		accumulator.add(seconds, num_removed);

		// Drain any leftover items outside the timer before the next round.
		team.run([&](uint32_t thread_index)
			{
				if (thread_index != k_producer_thread)
					return;

				for (uint32_t queue_index = 0; queue_index < num_threads; ++queue_index)
				{
					while (queues.try_pop(queue_index) != nullptr)
						;
				}
			});
	}

	// Exclude thread 0 (the producer) so thread_cv reflects consumer balance only.
	state.counters["thread_cv"] = coefficient_of_variation(num_removed_by_thread.data() + 1, num_consumers);
	state.counters["miss_pct"] = miss_percentage(num_missed_by_thread, num_removed_by_thread);
	state.counters["stall_pct"] = num_adds != 0 ? ((100.0 * double(num_stalled_adds)) / double(num_adds)) : 0.0;

	report_barrier_parks(state, team);
	accumulator.report(state);
}

static void register_stream_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_consumers = int64_t(num_performance_cores()) - 1;

	for (int64_t weight : k_stream_weights)
	{
		for (int64_t num_consumers = 1; num_consumers <= max_consumers; ++num_consumers)
			bench->Args({ num_consumers, weight });
	}

	bench->ArgNames({ "consumers", "weight" });
	bench->UseManualTime();
}

//////////////////////////////////////////////////////////////////////////

// Measures service fairness over a fixed population, as the counterpart to bench_fairness.cpp.
// Reports task_cv, thread_cv, and coverage_failure_pct. FIFO queues provide the fairness baseline.
template<typename queue_policy_t>
static void bm_tbb_q_fairness(benchmark::State& state)
{
	const uint32_t num_threads = uint32_t(state.range(0));
	const uint32_t weight = uint32_t(state.range(1));
	const uint32_t num_inflight = uint32_t(state.range(2));
	const uint32_t population = num_threads * k_population_per_thread;

	worker_team_t team(num_threads);
	bench_accumulator_t accumulator;

	queue_policy_t queues(num_threads, num_threads);

	// Single contiguous array so each joblet's index is its unique service-count ID.
	std::unique_ptr<bench_joblet_t[]> joblets(new bench_joblet_t[population]);

	std::vector<std::vector<uint64_t>> service_counts(num_threads, std::vector<uint64_t>(population, 0));
	std::vector<uint64_t> ops_by_thread(num_threads, 0);

	std::atomic<bool> starved{ false };
	uint64_t previous_total_ops = 0;

	// Stride initial pushes across threads so joblets start spread across queues.
	team.run([&](uint32_t thread_index)
		{
			for (uint32_t index = thread_index; index < population; index += num_threads)
				queues.push(thread_index, joblet_priority_t::normal, &joblets[index]);
		});

	for (auto _ : state)
	{
		const double seconds = team.run([&](uint32_t thread_index)
			{
				uint64_t* counts = service_counts[thread_index].data();
				const bench_clock_t::time_point deadline = team.deadline();

				bench_joblet_t* inflight[k_max_inflight] = {};
				uint32_t cursor = 0;
				uint64_t num_ops = 0;

				const auto take = [&]() -> bench_joblet_t*
					{
						for (uint32_t attempt = 0; attempt < k_max_starvation_attempts; ++attempt)
						{
							bench_joblet_t* removed = to_bench_joblet<bench_joblet_t>(queues.try_pop(thread_index));
							if (removed != nullptr)
								return removed;
						}

						starved.store(true, std::memory_order_relaxed);
						return nullptr;
					};

				for (uint32_t index = 0; index < num_inflight; ++index)
				{
					inflight[index] = take();
					if (inflight[index] == nullptr)
					{
						ops_by_thread[thread_index] += num_ops;
						return;
					}
				}

				do
				{
					for (uint32_t op_index = 0; op_index < k_ops_per_deadline_check; ++op_index)
					{
						bench_joblet_t* joblet = inflight[cursor];

						counts[joblet - joblets.get()] += 1;

						joblet->dispatch();

						spin(weight);

						queues.push(thread_index, joblet_priority_t::normal, joblet);

						bench_joblet_t* removed = take();
						if (removed == nullptr) [[unlikely]]
						{
							ops_by_thread[thread_index] += num_ops;
							return;
						}

						inflight[cursor] = removed;
						cursor = (cursor + 1 < num_inflight) ? (cursor + 1) : 0;
						++num_ops;
					}
				} while (bench_clock_t::now() < deadline);

				// Return inflight joblets so the population stays intact for the next round.
				for (uint32_t index = 0; index < num_inflight; ++index)
					queues.push(thread_index, joblet_priority_t::normal, inflight[index]);

				ops_by_thread[thread_index] += num_ops;
			});

		uint64_t total_ops = 0;
		for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
			total_ops += ops_by_thread[thread_index];

		state.SetIterationTime(seconds);
		accumulator.add(seconds, total_ops - previous_total_ops);
		previous_total_ops = total_ops;
	}

	if (starved.load(std::memory_order_relaxed))
		state.SkipWithError("A thread starved");

	std::vector<uint64_t> total_service_counts(population, 0);

	for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
	{
		const uint64_t* counts = service_counts[thread_index].data();

		for (uint32_t index = 0; index < population; ++index)
			total_service_counts[index] += counts[index];
	}

	uint64_t num_never_serviced = 0;
	for (uint32_t index = 0; index < population; ++index)
	{
		if (total_service_counts[index] == 0)
			++num_never_serviced;
	}

	state.counters["task_cv"] = coefficient_of_variation(total_service_counts.data(), population);
	state.counters["thread_cv"] = coefficient_of_variation(ops_by_thread.data(), num_threads);
	state.counters["coverage_failure_pct"] = (100.0 * double(num_never_serviced)) / double(population);

	report_barrier_parks(state, team);
	accumulator.report(state);
}

//////////////////////////////////////////////////////////////////////////
// Registration
//
// Each template instantiation uses an explicit Name() so Google Benchmark reports the policy name.

//////////////////////////////////////////////////////////////////////////

// Measures burst drain to empty, as the counterpart to bm_scaling_burst.
//
// Only the drain is timed. Because a drain ends with empty pops, this row exposes each policy's
// empty-scan floor: shared checks one queue, per_thread scans all queues, per_priority scans all
// queues at all priorities, and masked skips empty queues via bit masks but clears bits on empty.
template<typename queue_policy_t>
static void bm_tbb_q_burst(benchmark::State& state)
{
	const uint32_t num_threads = uint32_t(state.range(0));
	const uint32_t burst_per_thread = uint32_t(state.range(1));

	worker_team_t team(num_threads);
	joblet_pool_t<bench_joblet_t> pool(num_threads, burst_per_thread);
	bench_accumulator_t accumulator;

	queue_policy_t queues(num_threads, num_threads);

	const uint64_t population = uint64_t(num_threads) * burst_per_thread;

	std::vector<uint64_t> removed_by_thread(num_threads, 0);
	uint64_t previous_total = 0;

	// Track the best drain time across warm iterations to measure the empty-confirmation floor.
	double best_drain_seconds = std::numeric_limits<double>::max();

	for (auto _ : state)
	{
		// Fill outside the timer, as in bm_scaling_burst.
		team.run([&](uint32_t thread_index)
			{
				bench_joblet_t* joblets = pool.thread_slice(thread_index);

				for (uint32_t index = 0; index < burst_per_thread; ++index)
					queues.push(thread_index, joblet_priority_t::normal, &joblets[index]);
			});

		const double seconds = team.run([&](uint32_t thread_index)
			{
				uint64_t count = 0;

				// Use the same confirm-empty retry budget as bm_scaling_burst for an equal comparison.
				for (uint32_t attempt = 0; attempt < k_max_drain_attempts; )
				{
					if (queues.try_pop(thread_index) != nullptr)
					{
						++count;
						attempt = 0;
					}
					else
						++attempt;
				}

				removed_by_thread[thread_index] += count;
			});

		uint64_t total = 0;
		for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
			total += removed_by_thread[thread_index];

		if (total - previous_total != population) [[unlikely]]
		{
			state.SkipWithError("The burst did not fully drain, the confirm empty budget is too small");
			break;
		}

		state.SetIterationTime(seconds);
		accumulator.add(seconds, population);
		best_drain_seconds = std::min(best_drain_seconds, seconds);

		previous_total = total;
	}

	// Primary metric for burst drain comparisons, as in bm_scaling_burst.
	state.counters["drain_us"] = best_drain_seconds * 1.0e6;
	state.counters["thread_cv"] = coefficient_of_variation(removed_by_thread.data(), num_threads);

	report_barrier_parks(state, team);
	accumulator.report(state);
}

//////////////////////////////////////////////////////////////////////////

// Measures per-batch latency distribution for the local scaling workload, as the counterpart to
// bm_scaling_latency. Each sample is the mean over k_latency_batch_size operations.
template<typename queue_policy_t>
static void bm_tbb_q_latency(benchmark::State& state)
{
	const uint32_t num_threads = uint32_t(state.range(0));
	const uint32_t weight = uint32_t(state.range(1));

	worker_team_t team(num_threads);
	joblet_pool_t<bench_joblet_t> pool(num_threads, k_working_set_per_thread);
	bench_accumulator_t accumulator;

	queue_policy_t queues(num_threads, num_threads);

	// One histogram per thread to prevent cache-line contention on every batch.
	std::vector<latency_histogram_t> histograms(num_threads);

	std::atomic<bool> starved{ false };
	std::vector<uint64_t> ops_by_thread(num_threads, 0);
	uint64_t previous_total_ops = 0;

	team.run([&](uint32_t thread_index)
		{
			bench_joblet_t* joblets = pool.thread_slice(thread_index);

			for (uint32_t index = 0; index < k_working_set_per_thread; ++index)
				queues.push(thread_index, joblet_priority_t::normal, &joblets[index]);
		});

	for (auto _ : state)
	{
		const double seconds = team.run([&](uint32_t thread_index)
			{
				const uint64_t num_ops = run_latency_window(queues, thread_index, team, weight, histograms[thread_index]);

				if (num_ops == k_starved) [[unlikely]]
					starved.store(true, std::memory_order_relaxed);
				else
					ops_by_thread[thread_index] += num_ops;
			});

		uint64_t total_ops = 0;
		for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
			total_ops += ops_by_thread[thread_index];

		state.SetIterationTime(seconds);
		accumulator.add(seconds, total_ops - previous_total_ops);
		previous_total_ops = total_ops;
	}

	if (starved.load(std::memory_order_relaxed))
		state.SkipWithError("A thread starved, the working set is too small for this thread count");

	latency_histogram_t merged;
	for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
		merged.merge(histograms[thread_index]);

	merged.report(state);

	state.counters["thread_cv"] = coefficient_of_variation(ops_by_thread.data(), num_threads);

	report_barrier_parks(state, team);
	accumulator.report(state);
}

//////////////////////////////////////////////////////////////////////////

// Measures steady-state throughput under mixed priorities, as the counterpart to bm_priority_mix.
//
// per_priority_queue_t and masked_priority_queue_t enforce strict priority order and isolate
// whether mixed-priority slowdown comes from strict priority or linear queue scans.
// per_thread_queue_t drops priority order and serves as the no-priority control.
template<typename queue_policy_t>
static void bm_tbb_q_mix(benchmark::State& state)
{
	const uint32_t num_threads = uint32_t(state.range(0));
	const uint32_t mix_index = uint32_t(state.range(1));
	const uint32_t working_set = uint32_t(state.range(2));
	const priority_mix_t& mix = k_priority_mixes[mix_index];

	worker_team_t team(num_threads);
	joblet_pool_t<bench_joblet_t> pool(num_threads, working_set);
	bench_accumulator_t accumulator;

	queue_policy_t queues(num_threads, num_threads);

	std::vector<padded_random_state_t> random_states(num_threads);
	std::atomic<bool> starved{ false };
	std::atomic<uint32_t> max_retries{ 0 };
	std::vector<uint64_t> ops_by_thread(num_threads, 0);
	uint64_t previous_total_ops = 0;

	// Seed with the target mix distribution so the first window starts at steady state.
	team.run([&](uint32_t thread_index)
		{
			bench_joblet_t* joblets = pool.thread_slice(thread_index);

			random_states[thread_index].value = thread_index + 1;

			for (uint32_t index = 0; index < working_set; ++index)
				queues.push(thread_index, draw_priority(mix, random_states[thread_index].value), &joblets[index]);
		});

	for (auto _ : state)
	{
		const double seconds = team.run([&](uint32_t thread_index)
			{
				uint32_t thread_max_retries = 0;

				const uint64_t num_ops = run_mixed_window(queues, thread_index, team, mix,
					random_states[thread_index].value, thread_max_retries);

				if (num_ops == k_starved) [[unlikely]]
					starved.store(true, std::memory_order_relaxed);
				else
					ops_by_thread[thread_index] += num_ops;

				// Merge thread-local max_retries once at window end.
				uint32_t previous = max_retries.load(std::memory_order_relaxed);
				while (previous < thread_max_retries &&
					!max_retries.compare_exchange_weak(previous, thread_max_retries, std::memory_order_relaxed))
					;
			});

		uint64_t total_ops = 0;
		for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
			total_ops += ops_by_thread[thread_index];

		state.SetIterationTime(seconds);
		accumulator.add(seconds, total_ops - previous_total_ops);
		previous_total_ops = total_ops;
	}

	if (starved.load(std::memory_order_relaxed))
		state.SkipWithError("A thread starved, the mixed retry budget was exhausted");

	state.counters["max_retries"] = double(max_retries.load(std::memory_order_relaxed));
	state.counters["thread_cv"] = coefficient_of_variation(ops_by_thread.data(), num_threads);

	report_barrier_parks(state, team);
	accumulator.report(state);
}

//////////////////////////////////////////////////////////////////////////

// Measures push-to-dispatch latency of a single probe under low-priority background load, as the
// counterpart to bm_priority_latency.
//
// Thread 0 submits the probe into its own queue while loaders cycle low-priority work in theirs:
//  - per_priority_queue_t scans higher priorities across all queues and finds urgent probes.
//  - masked_priority_queue_t finds the probe directly through its priority bit mask.
//  - per_thread_queue_t never leaves a non-empty home queue, so it times out as the no-priority control.
template<typename queue_policy_t>
static void bm_tbb_q_priority_latency(benchmark::State& state)
{
	const uint32_t num_loaders = uint32_t(state.range(0));
	const joblet_priority_t probe_priority = joblet_priority_t(state.range(1));

	// Give the prober its own queue (thread 0) that no loader owns.
	static constexpr uint32_t k_prober_thread = 0;
	const uint32_t num_threads = num_loaders + 1;

	worker_team_t team(num_threads);
	joblet_pool_t<bench_joblet_t> pool(num_threads, k_load_per_thread);

	queue_policy_t queues(num_threads, num_threads);

	// Heap-allocate the 64 KB histogram to keep the stack frame small.
	std::vector<latency_histogram_t> histograms(1);
	probe_joblet_t probe;

	std::vector<uint64_t> load_ops_by_thread(num_threads, 0);
	std::atomic<bool> picked_up{ true };

	// Seed background low-priority work on loader queues only, outside the timer.
	team.run([&](uint32_t thread_index)
		{
			if (thread_index == k_prober_thread)
				return;

			bench_joblet_t* joblets = pool.thread_slice(thread_index);

			for (uint32_t index = 0; index < k_load_per_thread; ++index)
				queues.push(thread_index, joblet_priority_t::low, &joblets[index]);
		});

	for (auto _ : state)
	{
		const double seconds = team.run([&](uint32_t thread_index)
			{
				if (thread_index == k_prober_thread)
				{
					if (!run_probe_window(queues, thread_index, team, probe, probe_priority, histograms[0]))
						picked_up.store(false, std::memory_order_relaxed);

					return;
				}

				load_ops_by_thread[thread_index] += run_load_window(queues, thread_index, team, probe);
			});

		state.SetIterationTime(seconds);
	}

	uint64_t background_ops = 0;
	for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
		background_ops += load_ops_by_thread[thread_index];

	histograms[0].report(state);

	state.counters["background_ops"] = double(background_ops);
	state.counters["timed_out"] = picked_up.load(std::memory_order_relaxed) ? 0.0 : 1.0;

	report_barrier_parks(state, team);
}

//////////////////////////////////////////////////////////////////////////

template<typename queue_policy_t>
static void register_priority_sweep(benchmark::internal::Benchmark* bench)
{
	if constexpr (has_priorities<queue_policy_t>())
	{
		bench->DenseRange(0, int64_t(k_num_priorities) - 1);
	}
	else
	{
		// Policies without priority ignore the argument; pass realtime once to share one body.
		bench->Arg(int64_t(joblet_priority_t::realtime));
	}

	bench->ArgNames({ "priority" });
	bench->UseManualTime();
}

template<typename queue_policy_t>
static void bm_tbb_q_scaling_local(benchmark::State& state)
{
	run_tbb_q_scaling_local<queue_policy_t>(state, uint32_t(state.range(0)), uint32_t(state.range(1)), uint32_t(state.range(2)));
}

template<typename queue_policy_t>
static void register_thread_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	for (int64_t weight : k_weights)
	{
		for (int64_t num_threads = 1; num_threads <= max_threads; ++num_threads)
			bench->Args({ num_threads, weight, k_working_set_per_thread });
	}

	// High-occupancy control at weight 0, as in bench_scaling.cpp.
	for (int64_t num_threads = 1; num_threads <= max_threads; ++num_threads)
		bench->Args({ num_threads, 0, k_matched_working_set_per_thread });

	// Drained-queue control at weight 0, as in bench_scaling.cpp.
	for (int64_t num_threads = 1; num_threads <= max_threads; ++num_threads)
		bench->Args({ num_threads, 0, k_drained_working_set_per_thread });

	bench->ArgNames({ "threads", "weight", "joblets" });
	bench->UseManualTime();
}

static void register_latency_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	// Weight 0 only so payload work does not dilute scheduler tail latency.
	for (int64_t num_threads = 1; num_threads <= max_threads; ++num_threads)
		bench->Args({ num_threads, 0 });

	bench->ArgNames({ "threads", "weight" });
	bench->UseManualTime();
}

// Matches bm_priority_mix sweep parameters so comparison tables align.
static void register_mix_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	for (int64_t mix_index = 0; mix_index < int64_t(k_num_priority_mixes); ++mix_index)
	{
		for (int64_t num_threads = 1; num_threads <= max_threads; ++num_threads)
			bench->Args({ num_threads, mix_index, k_working_set_per_thread });
	}

	// High-occupancy control on mix 1 only.
	for (int64_t num_threads = 1; num_threads <= max_threads; ++num_threads)
		bench->Args({ num_threads, 1, k_matched_working_set_per_thread });

	bench->ArgNames({ "threads", "mix", "joblets" });
	bench->UseManualTime();
}

// Matches bm_priority_latency sweep parameters so comparison tables align.
static void register_probe_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_loaders = std::max(int64_t(num_performance_cores()) - 1, int64_t(1));

	for (int64_t num_loaders : { int64_t(1), max_loaders })
	{
		for (int64_t priority = 0; priority < int64_t(k_num_priorities); ++priority)
			bench->Args({ num_loaders, priority });

		if (max_loaders == 1)
			break;
	}

	bench->ArgNames({ "loaders", "probe_priority" });
	bench->UseManualTime();
}

static void register_burst_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	// Matches bench_scaling.cpp burst sizes.
	for (int64_t burst : { 8, 64, 512, 2048 })
	{
		for (int64_t num_threads = 1; num_threads <= max_threads; ++num_threads)
			bench->Args({ num_threads, burst });
	}

	bench->ArgNames({ "threads", "burst" });
	bench->UseManualTime();
}

static void register_consumer_sweep(benchmark::internal::Benchmark* bench)
{
	// Reserve one core for the producer.
	const int64_t max_consumers = int64_t(num_performance_cores()) - 1;

	for (int64_t num_consumers = 1; num_consumers <= max_consumers; ++num_consumers)
		bench->Arg(num_consumers);

	bench->ArgNames({ "consumers" });
	bench->UseManualTime();
}

static void register_fairness_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	for (int64_t num_inflight : { int64_t(1), int64_t(k_max_inflight) })
	{
		for (int64_t weight : { int64_t(0), int64_t(64) })
		{
			for (int64_t num_threads : { int64_t(1), max_threads / 2, max_threads })
			{
				if (num_threads >= 1)
					bench->Args({ num_threads, weight, num_inflight });
			}
		}
	}

	bench->ArgNames({ "threads", "weight", "inflight" });
	bench->UseManualTime();
}

BENCHMARK(bm_tbb_q_push<shared_queue_t>)->Apply(register_priority_sweep<shared_queue_t>)->Name("bm_tbb_q_push/queues:shared");
BENCHMARK(bm_tbb_q_push<per_thread_queue_t>)->Apply(register_priority_sweep<per_thread_queue_t>)->Name("bm_tbb_q_push/queues:per_thread");
BENCHMARK(bm_tbb_q_push<per_priority_queue_t>)->Apply(register_priority_sweep<per_priority_queue_t>)->Name("bm_tbb_q_push/queues:per_priority");
BENCHMARK(bm_tbb_q_push<masked_priority_queue_t>)->Apply(register_priority_sweep<masked_priority_queue_t>)->Name("bm_tbb_q_push/queues:masked");

BENCHMARK(bm_tbb_q_pop_hit<shared_queue_t>)->Apply(register_priority_sweep<shared_queue_t>)->Name("bm_tbb_q_pop_hit/queues:shared");
BENCHMARK(bm_tbb_q_pop_hit<per_thread_queue_t>)->Apply(register_priority_sweep<per_thread_queue_t>)->Name("bm_tbb_q_pop_hit/queues:per_thread");
BENCHMARK(bm_tbb_q_pop_hit<per_priority_queue_t>)->Apply(register_priority_sweep<per_priority_queue_t>)->Name("bm_tbb_q_pop_hit/queues:per_priority");
BENCHMARK(bm_tbb_q_pop_hit<masked_priority_queue_t>)->Apply(register_priority_sweep<masked_priority_queue_t>)->Name("bm_tbb_q_pop_hit/queues:masked");

BENCHMARK(bm_tbb_q_pop_miss<shared_queue_t>)->UseManualTime()->Name("bm_tbb_q_pop_miss/queues:shared");
BENCHMARK(bm_tbb_q_pop_miss<per_thread_queue_t>)->UseManualTime()->Name("bm_tbb_q_pop_miss/queues:per_thread");
BENCHMARK(bm_tbb_q_pop_miss<per_priority_queue_t>)->UseManualTime()->Name("bm_tbb_q_pop_miss/queues:per_priority");
BENCHMARK(bm_tbb_q_pop_miss<masked_priority_queue_t>)->UseManualTime()->Name("bm_tbb_q_pop_miss/queues:masked");

BENCHMARK(bm_tbb_q_pair<shared_queue_t>)->UseManualTime()->ArgName("resident")->Arg(0)->Arg(63)->Name("bm_tbb_q_pair/queues:shared");
BENCHMARK(bm_tbb_q_pair<per_thread_queue_t>)->UseManualTime()->ArgName("resident")->Arg(0)->Arg(63)->Name("bm_tbb_q_pair/queues:per_thread");
BENCHMARK(bm_tbb_q_pair<per_priority_queue_t>)->UseManualTime()->ArgName("resident")->Arg(0)->Arg(63)->Name("bm_tbb_q_pair/queues:per_priority");
BENCHMARK(bm_tbb_q_pair<masked_priority_queue_t>)->UseManualTime()->ArgName("resident")->Arg(0)->Arg(63)->Name("bm_tbb_q_pair/queues:masked");

// Omit shared_queue_t because it has no per-thread home queue to steal from.
BENCHMARK(bm_tbb_q_steal<per_thread_queue_t>)->UseManualTime()->Name("bm_tbb_q_steal/queues:per_thread");
BENCHMARK(bm_tbb_q_steal<per_priority_queue_t>)->UseManualTime()->Name("bm_tbb_q_steal/queues:per_priority");
BENCHMARK(bm_tbb_q_steal<masked_priority_queue_t>)->UseManualTime()->Name("bm_tbb_q_steal/queues:masked");

BENCHMARK(bm_tbb_q_scaling_local<shared_queue_t>)->Apply(register_thread_sweep<shared_queue_t>)->Name("bm_tbb_q_scaling_local/queues:shared");
BENCHMARK(bm_tbb_q_scaling_local<per_thread_queue_t>)->Apply(register_thread_sweep<per_thread_queue_t>)->Name("bm_tbb_q_scaling_local/queues:per_thread");
BENCHMARK(bm_tbb_q_scaling_local<per_priority_queue_t>)->Apply(register_thread_sweep<per_priority_queue_t>)->Name("bm_tbb_q_scaling_local/queues:per_priority");
BENCHMARK(bm_tbb_q_scaling_local<masked_priority_queue_t>)->Apply(register_thread_sweep<masked_priority_queue_t>)->Name("bm_tbb_q_scaling_local/queues:masked");

// Control arm for bm_scaling_local_payload on per_thread_queue_t, which has no priority overhead.
[[maybe_unused]] static const bool k_tbb_q_scaling_local_payload_rows = register_payload_rows("bm_tbb_q_scaling_local_payload/queues:per_thread",
	[](benchmark::State& state, uint32_t weight) { run_tbb_q_scaling_local<per_thread_queue_t, true>(state, uint32_t(state.range(0)), weight, k_working_set_per_thread); });

// Omit shared_queue_t because it has no queue count axis; its result matches 1 queue here.
BENCHMARK(bm_tbb_q_scaling_aliased<per_thread_queue_t>)->Apply([](benchmark::internal::Benchmark* bench)
	{
		// Share register_aliasing_sweep with bm_scaling_aliased so both arms stay identical.
		register_aliasing_sweep(bench, "queues");
	})->Name("bm_tbb_q_scaling_aliased/queues:per_thread");

BENCHMARK(bm_tbb_q_scaling_steal<shared_queue_t>)->Apply(register_consumer_sweep)->Name("bm_tbb_q_scaling_steal/queues:shared");
BENCHMARK(bm_tbb_q_scaling_steal<per_thread_queue_t>)->Apply(register_consumer_sweep)->Name("bm_tbb_q_scaling_steal/queues:per_thread");
BENCHMARK(bm_tbb_q_scaling_stream<shared_queue_t>)->Apply(register_stream_sweep)->Name("bm_tbb_q_scaling_stream/queues:shared");
BENCHMARK(bm_tbb_q_scaling_stream<per_thread_queue_t>)->Apply(register_stream_sweep)->Name("bm_tbb_q_scaling_stream/queues:per_thread");

BENCHMARK(bm_tbb_q_fairness<shared_queue_t>)->Apply(register_fairness_sweep)->Name("bm_tbb_q_fairness/queues:shared");
BENCHMARK(bm_tbb_q_fairness<per_thread_queue_t>)->Apply(register_fairness_sweep)->Name("bm_tbb_q_fairness/queues:per_thread");

BENCHMARK(bm_tbb_q_latency<shared_queue_t>)->Apply(register_latency_sweep)->Name("bm_tbb_q_latency/queues:shared");
BENCHMARK(bm_tbb_q_latency<per_thread_queue_t>)->Apply(register_latency_sweep)->Name("bm_tbb_q_latency/queues:per_thread");
BENCHMARK(bm_tbb_q_latency<per_priority_queue_t>)->Apply(register_latency_sweep)->Name("bm_tbb_q_latency/queues:per_priority");
BENCHMARK(bm_tbb_q_latency<masked_priority_queue_t>)->Apply(register_latency_sweep)->Name("bm_tbb_q_latency/queues:masked");

// Run priority benchmarks on both priority policies plus per_thread_queue_t as the no-priority
// control. Omit shared_queue_t because it lacks both priority and locality.
BENCHMARK(bm_tbb_q_mix<per_priority_queue_t>)->Apply(register_mix_sweep)->Name("bm_tbb_q_mix/queues:per_priority");
BENCHMARK(bm_tbb_q_mix<per_thread_queue_t>)->Apply(register_mix_sweep)->Name("bm_tbb_q_mix/queues:per_thread");
BENCHMARK(bm_tbb_q_mix<masked_priority_queue_t>)->Apply(register_mix_sweep)->Name("bm_tbb_q_mix/queues:masked");

BENCHMARK(bm_tbb_q_priority_latency<per_priority_queue_t>)->Apply(register_probe_sweep)->Name("bm_tbb_q_priority_latency/queues:per_priority");
BENCHMARK(bm_tbb_q_priority_latency<per_thread_queue_t>)->Apply(register_probe_sweep)->Name("bm_tbb_q_priority_latency/queues:per_thread");
BENCHMARK(bm_tbb_q_priority_latency<masked_priority_queue_t>)->Apply(register_probe_sweep)->Name("bm_tbb_q_priority_latency/queues:masked");

BENCHMARK(bm_tbb_q_burst<shared_queue_t>)->Apply(register_burst_sweep)->Name("bm_tbb_q_burst/queues:shared");
BENCHMARK(bm_tbb_q_burst<per_thread_queue_t>)->Apply(register_burst_sweep)->Name("bm_tbb_q_burst/queues:per_thread");
BENCHMARK(bm_tbb_q_burst<per_priority_queue_t>)->Apply(register_burst_sweep)->Name("bm_tbb_q_burst/queues:per_priority");
BENCHMARK(bm_tbb_q_burst<masked_priority_queue_t>)->Apply(register_burst_sweep)->Name("bm_tbb_q_burst/queues:masked");

//////////////////////////////////////////////////////////////////////////

// Measures N producers and one consumer, as the counterpart to bm_mpsc in bench_mpsc.cpp.
// Shares the joblet type, flow control, priority mixes, and worker loops from bench_mpsc_workload.h.
//
// Three priority-ordered queue layouts are registered:
//  - per_priority with 1 shared queue per priority (rivals 1-subtree joblet).
//  - per_priority with 1 queue per producer per priority (rivals subtree_per_producer).
//  - masked with 1 queue per producer per priority (adds bit mask lookup; omitted for 1 queue).
template<typename queue_policy_t, bool shared_queues>
static void bm_tbb_q_mpsc(benchmark::State& state)
{
	const uint32_t num_producers = uint32_t(state.range(0));
	const priority_mix_t& mix = k_priority_mixes[state.range(1)];
	const uint32_t num_threads = num_producers + 1;

	worker_team_t team(num_threads);
	joblet_pool_t<mpsc_joblet_t> pool(num_threads, k_mpsc_joblets_per_producer);
	bench_accumulator_t accumulator;

	queue_policy_t queues(num_threads, shared_queues ? 1 : num_threads);

	std::vector<mpsc_return_ring_t> rings(num_threads);
	std::vector<latency_histogram_t> histograms(k_num_priorities);
	std::vector<padded_random_state_t> random_states(num_threads);

	for (uint32_t thread_index = 1; thread_index < num_threads; ++thread_index)
	{
		rings[thread_index].reset(pool.thread_slice(thread_index), thread_index);
		random_states[thread_index].value = 0x9e3779b9u + (thread_index * 0x85ebca6bu);
	}

	std::vector<uint64_t> num_added(num_threads, 0);
	std::vector<uint64_t> num_waited(num_threads, 0);
	uint64_t num_removed = 0;
	uint64_t num_missed = 0;
	uint32_t round = 0;

	for (auto _ : state)
	{
		++round;

		uint64_t window_removed = 0;

		const double seconds = team.run([&](uint32_t thread_index)
			{
				queue_scheduler_t<queue_policy_t> scheduler{ queues, thread_index };

				if (thread_index == k_mpsc_consumer_thread)
				{
					const mpsc_consumer_result_t result = run_mpsc_consumer(scheduler, rings.data(), round,
						team.deadline(), histograms.data());

					window_removed = result.num_removed;
					num_missed += result.num_missed;
					return;
				}

				const mpsc_producer_result_t result = run_mpsc_producer(scheduler, rings[thread_index], mix,
					random_states[thread_index].value, round, team.deadline());

				num_added[thread_index] += result.num_added;
				num_waited[thread_index] += result.num_waited;
			});

		state.SetIterationTime(seconds);
		accumulator.add(seconds, window_removed);
		num_removed += window_removed;
	}

	uint64_t total_added = 0;
	uint64_t total_waited = 0;
	for (uint32_t thread_index = 1; thread_index < num_threads; ++thread_index)
	{
		total_added += num_added[thread_index];
		total_waited += num_waited[thread_index];
	}

	const uint64_t num_attempts = num_removed + num_missed;
	state.counters["miss_pct"] = num_attempts != 0 ? (100.0 * double(num_missed)) / double(num_attempts) : 0.0;
	state.counters["stall_pct"] = total_added != 0 ? (100.0 * double(total_waited)) / double(total_added) : 0.0;

	std::vector<latency_histogram_t> all_samples(1);
	report_mpsc_latency(state, histograms.data(), all_samples[0]);

	report_barrier_parks(state, team);
	accumulator.report(state);
}

BENCHMARK(bm_tbb_q_mpsc<per_priority_queue_t, true>)->Apply(register_mpsc_sweep)->Name("bm_tbb_q_mpsc/queues:per_priority/structure:shared");
BENCHMARK(bm_tbb_q_mpsc<per_priority_queue_t, false>)->Apply(register_mpsc_sweep)->Name("bm_tbb_q_mpsc/queues:per_priority/structure:per_producer");
BENCHMARK(bm_tbb_q_mpsc<masked_priority_queue_t, false>)->Apply(register_mpsc_sweep)->Name("bm_tbb_q_mpsc/queues:masked/structure:per_producer");

#endif	// JOBLET_BENCH_COMPARE_TBB
