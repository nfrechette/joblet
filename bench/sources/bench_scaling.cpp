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

#include "bench_utils.h"

#include <vector>

using namespace joblet;
using namespace joblet_bench;

// Number of joblets each thread seeds into its subtree before the timed window.
//
// Each removal immediately adds the joblet back, so the population stays constant and
// inside one leaf (64 entries, or 1.6% of a subtree). Because the leaf is full, the
// descent bias reaches lane 63 and carries into the next leaf. On an owned subtree,
// that carry wraps back immediately. On a shared subtree, it lands on another thread's
// leaf, so bm_scaling_aliased sweeps k_aliased_working_sets instead (see bench_utils.h).
static constexpr uint32_t k_working_set_per_thread = 64;

// Second occupancy point: 25% of a 4096-entry subtree (8192 total joblets at 8 threads).
// This matches the fill ratio and population of Work Contracts' throughput benchmarks,
// and stays well below the full-subtree borrow and evict boundary in bench_full_tree.cpp.
static constexpr uint32_t k_matched_working_set_per_thread = 1024;

// Third occupancy point: one joblet per thread, where every removal empties its leaf.
//
// At 64 or 1024 joblets per thread, no leaf goes empty, so clears never reach the subtree
// or root masks. At 1 joblet per thread, every removal clears both masks and every add
// sets them again (four read-modify-writes per pair instead of one). Each thread adds back
// into its own subtree, so its next removal always finds its own joblet without starvation.
static constexpr uint32_t k_drained_working_set_per_thread = 1;

// Retry limit for drain loops. Each miss runs inside the timed window, so the limit stays
// small enough to hide from total time while it survives transient reservation CAS losses.
static constexpr uint32_t k_max_drain_attempts = 64;

// Contention weights between tree operations. Zero isolates pure scheduler overhead.
static constexpr int64_t k_weights[] = { 0, 64, 256 };

namespace
{
	// Seeds each thread's joblet slice into its own subtree outside any timed window.
	void fill_working_set(worker_team_t& team, joblet_pool_t<bench_joblet_t>& pool, uint32_t num_joblets_per_thread,
		joblet_priority_t priority)
	{
		tree_t& tree = *team.tree();

		team.run([&](uint32_t thread_index)
			{
				thread_context_t& context = team.context(thread_index);

				bench_joblet_t* joblets = pool.thread_slice(thread_index);

				for (uint32_t index = 0; index < num_joblets_per_thread; ++index)
					tree.add(context, joblets[index], uint32_t(priority));
			});
	}

	// Verifies that all resident joblets sit at the swept priority.
	// Runs between windows via worker_team_t::last_round_stats so the timed loop pays no cost.
	void check_resident_priority(benchmark::State& state, const worker_team_t& team, joblet_priority_t priority)
	{
		const tree_stats_t stats = team.last_round_stats();

		if (stats.num_joblets[uint32_t(priority)] != stats.num_total_joblets)
			state.SkipWithError("The population is not all at the swept priority");
	}

	// Removes a joblet, dispatches it, runs the payload, and adds it back until the deadline.
	// Returns the completed pair count, or k_starved when retries exceed k_max_starvation_attempts.
	//
	// Dispatches each joblet to match real caller work and Work Contracts' execute_next_contract.
	// All joblets share one priority, so each removal exits the unrolled priority loop at the
	// same test. has_payload is true only for the payload rows (see spin_job).
	template<bool has_payload = false>
	uint64_t run_window(thread_context_t& context, const worker_team_t& team, uint32_t weight,
		joblet_priority_t priority)
	{
		// Hoist the tree reference out of the loop to avoid extra reads through the shared team.
		tree_t& tree = *team.tree();

		const bench_clock_t::time_point deadline = team.deadline();
		uint64_t num_ops = 0;

		do
		{
			for (uint32_t op_index = 0; op_index < k_ops_per_deadline_check; ++op_index)
			{
				joblet_t* joblet = nullptr;

				for (uint32_t attempt = 0; joblet == nullptr; ++attempt)
				{
					if (attempt >= k_max_starvation_attempts) [[unlikely]]
						return k_starved;

					joblet = tree.try_remove(context);
				}

				// Cast back to the caller's joblet type and invoke its work.
				to_bench_joblet<bench_joblet_t>(joblet)->dispatch();

				spin_job<has_payload>(weight);

				tree.add(context, *joblet, uint32_t(priority));
				++num_ops;
			}
		} while (bench_clock_t::now() < deadline);

		return num_ops;
	}

	// Runs the same loop as run_window, but times every batch of k_latency_batch_size pairs.
	// A single operation is shorter than one clock tick, so batches make the latency distribution
	// measurable (see latency_histogram_t). Reuses each batch end timestamp for the deadline check.
	uint64_t run_latency_window(thread_context_t& context, const worker_team_t& team, uint32_t weight, latency_histogram_t& histogram)
	{
		tree_t& tree = *team.tree();

		const bench_clock_t::time_point deadline = team.deadline();
		uint64_t num_ops = 0;

		bench_clock_t::time_point batch_start = bench_clock_t::now();

		do
		{
			for (uint32_t op_index = 0; op_index < k_latency_batch_size; ++op_index)
			{
				joblet_t* joblet = nullptr;

				for (uint32_t attempt = 0; joblet == nullptr; ++attempt)
				{
					if (attempt >= k_max_starvation_attempts) [[unlikely]]
						return k_starved;

					joblet = tree.try_remove(context);
				}

				to_bench_joblet<bench_joblet_t>(joblet)->dispatch();

				spin(weight);

				tree.add(context, *joblet, uint32_t(joblet_priority_t::normal));
			}

			const bench_clock_t::time_point batch_end = bench_clock_t::now();

			// Record the per-operation mean of the batch so percentiles match ns_per_op units.
			const double batch_ns = elapsed_seconds(batch_start, batch_end) * 1.0e9;
			histogram.add(batch_ns / double(k_latency_batch_size));

			num_ops += k_latency_batch_size;
			batch_start = batch_end;
		} while (batch_start < deadline);

		return num_ops;
	}

}

//////////////////////////////////////////////////////////////////////////

// Measures N threads over N subtrees, each seeded with its own work.
//
// Each thread finds work in its own subtree, so descents touch uncontended cache lines and
// reservation CAS operations rarely conflict. Threads add removed joblets back to their own
// subtrees, so joblets migrate over time and the row measures the true steady state.
//
// Also sweeps occupancy (to verify that descent cost stays flat across fill levels) and
// single resident priority (to measure where the unrolled priority loop exits).
// has_payload is true only for the payload rows (see spin_job).
template<bool has_payload = false>
static void run_scaling_local(benchmark::State& state, uint32_t num_threads, uint32_t weight, uint32_t working_set, joblet_priority_t priority)
{

	tree_t tree(num_threads);

	worker_team_t team(num_threads, &tree);
	joblet_pool_t<bench_joblet_t> pool(num_threads, working_set);
	bench_accumulator_t accumulator;

	fill_working_set(team, pool, working_set, priority);
	check_fast_path(state, team);
	check_resident_priority(state, team, priority);

	std::atomic<bool> starved{false};
	std::vector<uint64_t> ops_by_thread(num_threads, 0);
	uint64_t previous_total_ops = 0;

	for (auto _ : state)
	{
		const double seconds = team.run([&](uint32_t thread_index)
			{
				thread_context_t& context = team.context(thread_index);

				const uint64_t num_ops = run_window<has_payload>(context, team, weight, priority);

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

	// Every thread runs for the same duration, so thread_cv measures throughput spread across threads.
	state.counters["thread_cv"] = coefficient_of_variation(ops_by_thread.data(), num_threads);

	check_fast_path(state, team);
	drain_tree(state, team);

	report_barrier_parks(state, team);
	accumulator.report(state);
}

static void bm_scaling_local(benchmark::State& state)
{
	run_scaling_local(state, uint32_t(state.range(0)), uint32_t(state.range(1)), uint32_t(state.range(2)), joblet_priority_t(uint32_t(state.range(3))));
}

static void register_thread_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	// Baseline priority held fixed by the weight and occupancy sweeps.
	static constexpr int64_t k_normal = int64_t(joblet_priority_t::normal);

	for (int64_t weight : k_weights)
	{
		for (int64_t num_threads = 1; num_threads <= max_threads; ++num_threads)
			bench->Args({ num_threads, weight, k_working_set_per_thread, k_normal });
	}

	// Run the occupancy sweep at weight 0 only, because payload work dilutes tree fill effects.
	for (int64_t num_threads = 1; num_threads <= max_threads; ++num_threads)
		bench->Args({ num_threads, 0, k_matched_working_set_per_thread, k_normal });

	// Run the drained-leaf point at weight 0 for the same reason.
	for (int64_t num_threads = 1; num_threads <= max_threads; ++num_threads)
		bench->Args({ num_threads, 0, k_drained_working_set_per_thread, k_normal });

	// Run the priority sweep at weight 0 and the baseline population so payload work does not
	// dilute the unrolled mask test cost. Skip normal because the weight sweep already covers it.
	for (int64_t priority = 0; priority < int64_t(k_num_priorities); ++priority)
	{
		if (priority == k_normal)
			continue;

		for (int64_t num_threads = 1; num_threads <= max_threads; ++num_threads)
			bench->Args({ num_threads, 0, k_working_set_per_thread, priority });
	}

	bench->ArgNames({ "threads", "weight", "joblets", "priority" });
	bench->UseManualTime();
}

BENCHMARK(bm_scaling_local)->Apply(register_thread_sweep);

// Measures bm_scaling_local across payload kinds at the baseline population and normal priority.
[[maybe_unused]] static const bool k_scaling_local_payload_rows = register_payload_rows("bm_scaling_local_payload",
	[](benchmark::State& state, uint32_t weight) { run_scaling_local<true>(state, uint32_t(state.range(0)), weight, k_working_set_per_thread, joblet_priority_t::normal); });

//////////////////////////////////////////////////////////////////////////

// Reports the batch latency distribution of bm_scaling_local instead of a mean.
//
// Kept separate from bm_scaling_local so clock reads do not alter the headline throughput row.
// Each sample is the mean over k_latency_batch_size operations because one operation is
// shorter than one clock tick. A p99 near p50 shows no tail; a high max shows a stall.
static void bm_scaling_latency(benchmark::State& state)
{
	const uint32_t num_threads = uint32_t(state.range(0));
	const uint32_t weight = uint32_t(state.range(1));

	tree_t tree(num_threads);

	worker_team_t team(num_threads, &tree);
	joblet_pool_t<bench_joblet_t> pool(num_threads, k_working_set_per_thread);
	bench_accumulator_t accumulator;

	fill_working_set(team, pool, k_working_set_per_thread, joblet_priority_t::normal);
	check_fast_path(state, team);

	// Keep one histogram per thread and merge after the last window to avoid cache-line contention.
	std::vector<latency_histogram_t> histograms(num_threads);

	std::atomic<bool> starved{false};
	std::vector<uint64_t> ops_by_thread(num_threads, 0);
	uint64_t previous_total_ops = 0;

	for (auto _ : state)
	{
		const double seconds = team.run([&](uint32_t thread_index)
			{
				thread_context_t& context = team.context(thread_index);

				const uint64_t num_ops = run_latency_window(context, team, weight, histograms[thread_index]);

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

	check_fast_path(state, team);
	drain_tree(state, team);

	report_barrier_parks(state, team);
	accumulator.report(state);
}

static void register_latency_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	// Run at weight 0 only so payload work does not hide scheduler latency tails.
	for (int64_t num_threads = 1; num_threads <= max_threads; ++num_threads)
		bench->Args({ num_threads, 0 });

	bench->ArgNames({ "threads", "weight" });
	bench->UseManualTime();
}

BENCHMARK(bm_scaling_latency)->Apply(register_latency_sweep);

//////////////////////////////////////////////////////////////////////////

// Measures N threads over fewer subtrees so threads share subtrees and contend on masks.
//
// At one subtree, all threads descend the same masks and race on the same reservation CAS.
// At one subtree per thread, no threads share a subtree. The resident axis sweeps the 64-joblet
// single-leaf boundary: below 64, a thread stays in one leaf; at 64 or above, the descent
// bias carries into other threads' leaves (see k_aliased_working_sets in bench_utils.h).
static void bm_scaling_aliased(benchmark::State& state)
{
	const uint32_t num_subtrees = uint32_t(state.range(0));
	const uint32_t weight = uint32_t(state.range(1));
	const uint32_t working_set = uint32_t(state.range(2));
	const uint32_t num_threads = num_performance_cores();

	tree_t tree(num_subtrees);

	worker_team_t team(num_threads, &tree);
	joblet_pool_t<bench_joblet_t> pool(num_threads, working_set);
	bench_accumulator_t accumulator;

	// Hold priority at normal so subtree count and resident count are the only variables.
	fill_working_set(team, pool, working_set, joblet_priority_t::normal);
	check_fast_path(state, team);

	std::atomic<bool> starved{false};
	std::vector<uint64_t> ops_by_thread(num_threads, 0);
	uint64_t previous_total_ops = 0;

	for (auto _ : state)
	{
		const double seconds = team.run([&](uint32_t thread_index)
			{
				thread_context_t& context = team.context(thread_index);

				const uint64_t num_ops = run_window(context, team, weight, joblet_priority_t::normal);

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

	// Every thread runs for the same duration, so thread_cv measures throughput spread across threads.
	state.counters["thread_cv"] = coefficient_of_variation(ops_by_thread.data(), num_threads);

	check_fast_path(state, team);
	drain_tree(state, team);

	report_barrier_parks(state, team);
	accumulator.report(state);
}

// Uses the shared sweep in bench_utils.h so this row aligns with the oneTBB comparison arm.
BENCHMARK(bm_scaling_aliased)->Apply([](benchmark::internal::Benchmark* bench)
	{
		register_aliasing_sweep(bench, "subtrees");
	});

//////////////////////////////////////////////////////////////////////////

// Measures one producer that seeds its own subtree outside the clock while N consumers drain it.
//
// Every consumer owns an empty subtree, so every removal misses locally, descends from the
// root, and contends on the producer's leaf lines. thread_cv reports how evenly consumers
// divide the batch under this convoy.
static void bm_scaling_steal(benchmark::State& state)
{
	const uint32_t num_consumers = uint32_t(state.range(0));
	const uint32_t num_threads = num_consumers + 1;
	static constexpr uint32_t k_producer_thread = 0;

	// Large enough to measure steady-state steals, yet inside one subtree to avoid borrow/evict paths.
	static constexpr uint32_t k_steal_batch = k_batch_size;

	// Assign one subtree per thread so consumer subtrees stay empty and force root descents.
	tree_t tree(num_threads);

	worker_team_t team(num_threads, &tree);
	joblet_pool_t<bench_joblet_t> pool(1, k_steal_batch);
	bench_accumulator_t accumulator;

	std::vector<uint64_t> num_removed_by_thread(num_threads, 0);
	std::vector<uint64_t> num_missed_by_thread(num_threads, 0);

	for (auto _ : state)
	{
		team.run([&](uint32_t thread_index)
			{
				thread_context_t& context = team.context(thread_index);

				if (thread_index != k_producer_thread)
					return;

				bench_joblet_t* joblets = pool.thread_slice(0);

				for (uint32_t index = 0; index < k_steal_batch; ++index)
					tree.add(context, joblets[index], uint32_t(joblet_priority_t::normal));
			});

		check_fast_path(state, team);

		std::vector<uint64_t> num_removed_this_round(num_threads, 0);

		const double seconds = team.run([&](uint32_t thread_index)
			{
				if (thread_index == k_producer_thread)
					return;

				thread_context_t& context = team.context(thread_index);

				uint64_t count = 0;
				uint64_t num_missed = 0;

				// Retry after empty attempts because try_remove can lose a race before the tree is empty.
				for (uint32_t attempt = 0; attempt < k_max_drain_attempts; )
				{
					joblet_t* joblet = tree.try_remove(context);

					if (joblet != nullptr)
					{
						// Dispatch each joblet to match the other multi-threaded benchmarks.
						to_bench_joblet<bench_joblet_t>(joblet)->dispatch();
						++count;
						attempt = 0;
					}
					else
					{
						++num_missed;
						++attempt;
					}
				}

				num_removed_this_round[thread_index] = count;
				num_missed_by_thread[thread_index] += num_missed;
			});

		uint64_t num_removed = 0;
		for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
		{
			num_removed += num_removed_this_round[thread_index];
			num_removed_by_thread[thread_index] += num_removed_this_round[thread_index];
		}

		state.SetIterationTime(seconds);
		accumulator.add(seconds, num_removed);

		drain_tree(state, team);
	}

	// Exclude the producer from thread_cv because it performs zero removals.
	state.counters["thread_cv"] = coefficient_of_variation(num_removed_by_thread.data() + 1, num_consumers);

	// Share of failed attempts. Because the fixed batch divides across consumers while the drain
	// tail does not, miss_pct rises with consumer count (see bm_scaling_stream for the unbounded case).
	state.counters["miss_pct"] = miss_percentage(num_missed_by_thread, num_removed_by_thread);

	report_barrier_parks(state, team);
	accumulator.report(state);
}

static void register_consumer_sweep(benchmark::internal::Benchmark* bench)
{
	// Reserve one performance core for the producer.
	const int64_t max_consumers = int64_t(num_performance_cores()) - 1;

	for (int64_t num_consumers = 1; num_consumers <= max_consumers; ++num_consumers)
		bench->Arg(num_consumers);

	bench->ArgNames({ "consumers" });
	bench->UseManualTime();
}

BENCHMARK(bm_scaling_steal)->Apply(register_consumer_sweep);

//////////////////////////////////////////////////////////////////////////

// Measures one producer that adds work while N consumers drain it inside the timed window.
//
// Unlike bm_scaling_steal, the producer's fetch_or on leaf work masks contends directly with
// consumer reservation CAS operations on the same cache lines. Each consumer also receives
// k_stream_per_consumer joblets instead of a fixed batch split across consumers.
//
// At weight 0, one producer cannot saturate several consumers and the tree runs near empty.
// Higher weights slow consumers so residency hits k_max_resident and the convoy forms.
// stall_pct and miss_pct show whether the producer or the consumers bottleneck each point.
static void bm_scaling_stream(benchmark::State& state)
{
	const uint32_t num_consumers = uint32_t(state.range(0));
	const uint32_t weight = uint32_t(state.range(1));
	const uint32_t num_threads = num_consumers + 1;
	static constexpr uint32_t k_producer_thread = 0;

	// Total work scales with consumer count rather than a fixed batch divided among consumers.
	const uint32_t num_streamed = k_stream_per_consumer * num_consumers;

	// Assign one subtree per thread so consumer subtrees stay empty and force root descents.
	tree_t tree(num_threads);

	worker_team_t team(num_threads, &tree);
	joblet_pool_t<bench_joblet_t> pool(1, num_streamed);
	bench_accumulator_t accumulator;

	// Each consumer publishes its removal count on its own cache line. The producer reads these
	// counts only when its local bound reaches k_max_resident, which keeps flow control off the
	// coherence path on most adds.
	std::vector<padded_counter_t> num_removed_published(num_threads);

	// Signals end of stream so consumers start the drain retry budget only after the last add.
	// Uses release/acquire so consumers that observe producer_done see every prior add.
	std::atomic<bool> producer_done{ false };
	std::atomic<bool> producer_starved{ false };

	std::vector<uint64_t> num_removed_by_thread(num_threads, 0);
	std::vector<uint64_t> num_missed_by_thread(num_threads, 0);

	uint64_t num_stalled_adds = 0;
	uint64_t num_adds = 0;

	// Allocate once outside the loop so inter-round gaps do not cause worker barrier parks.
	std::vector<uint64_t> num_removed_this_round(num_threads, 0);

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
				thread_context_t& context = team.context(thread_index);

				if (thread_index == k_producer_thread)
				{
					bench_joblet_t* joblets = pool.thread_slice(0);

					uint64_t num_added = 0;
					uint64_t num_removed = 0;

					for (uint32_t index = 0; index < num_streamed; ++index)
					{
						// Check the stale local count first and refresh only when the tree may be full.
						// A stale count can only be low, so it stalls early at worst and reads once per cap.
						if ((num_added - num_removed) >= k_max_resident) [[unlikely]]
						{
							++num_stalled_adds;

							num_removed = wait_for_room(num_removed_published.data(), num_threads, num_added);

							if (num_removed == k_producer_stalled) [[unlikely]]
							{
								producer_starved.store(true, std::memory_order_relaxed);
								break;
							}
						}

						tree.add(context, joblets[index], uint32_t(joblet_priority_t::normal));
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
					joblet_t* joblet = tree.try_remove(context);

					if (joblet != nullptr)
					{
						to_bench_joblet<bench_joblet_t>(joblet)->dispatch();

						// Consumer payload between removals; controls whether one producer can keep the tree full.
						spin(weight);

						++count;
						attempt = 0;

						num_removed_published[thread_index].value.store(count, std::memory_order_relaxed);
					}
					else
					{
						++num_missed;

						// Count misses toward the drain limit only after the producer finishes the stream.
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

		// Verify that consumers drained every joblet so none carry over as already-added next round.
		if (num_removed != num_streamed) [[unlikely]]
		{
			state.SkipWithError("The stream did not fully drain, the confirm empty budget is too small");
			break;
		}

		state.SetIterationTime(seconds);
		accumulator.add(seconds, num_removed);
	}

	// Exclude the producer from thread_cv because it performs zero removals.
	state.counters["thread_cv"] = coefficient_of_variation(num_removed_by_thread.data() + 1, num_consumers);

	// Share of failed removal attempts. Read with stall_pct: misses with low stalls mean the
	// producer fell behind; misses with high stalls mean consumers lost races to other consumers.
	state.counters["miss_pct"] = miss_percentage(num_missed_by_thread, num_removed_by_thread);

	// Share of adds that waited for room. High stall_pct means residency stayed at the cap;
	// low stall_pct with high miss_pct means the producer rate limited the pipeline.
	state.counters["stall_pct"] = num_adds != 0 ? ((100.0 * double(num_stalled_adds)) / double(num_adds)) : 0.0;

	report_barrier_parks(state, team);
	accumulator.report(state);

	// Drain once at the end to clean up any round that exited early on error.
	drain_tree(state, team);
}

static void register_stream_sweep(benchmark::internal::Benchmark* bench)
{
	// Reserve one performance core for the producer.
	const int64_t max_consumers = int64_t(num_performance_cores()) - 1;

	// Sweep weight to move from producer-limited (empty tree) to consumer-limited (full convoy).
	for (int64_t weight : k_stream_weights)
	{
		for (int64_t num_consumers = 1; num_consumers <= max_consumers; ++num_consumers)
			bench->Args({ num_consumers, weight });
	}

	bench->ArgNames({ "consumers", "weight" });
	bench->UseManualTime();
}

BENCHMARK(bm_scaling_stream)->Apply(register_stream_sweep);

//////////////////////////////////////////////////////////////////////////

// Measures the time to drain a burst of work to empty.
//
// Steady-state rows add back every removed joblet and never empty the tree. Real job systems
// often drain bursts to empty, where scan-based structures pay a fixed empty-detection floor
// across all slots. joblet checks the root mask in one load, so per-item cost stays flat
// across burst sizes.
//
// Only the drain is timed. The fill runs in a separate untimed round so the tree is full
// before any thread starts to drain.
static void bm_scaling_burst(benchmark::State& state)
{
	const uint32_t num_threads = uint32_t(state.range(0));
	const uint32_t burst_per_thread = uint32_t(state.range(1));

	tree_t tree(num_threads);

	worker_team_t team(num_threads, &tree);
	joblet_pool_t<bench_joblet_t> pool(num_threads, burst_per_thread);
	bench_accumulator_t accumulator;

	const uint64_t population = uint64_t(num_threads) * burst_per_thread;

	std::vector<uint64_t> removed_by_thread(num_threads, 0);
	std::vector<uint64_t> missed_by_thread(num_threads, 0);
	uint64_t previous_total = 0;

	// Track the minimum drain time across warm iterations to isolate the true floor without noise.
	double best_drain_seconds = std::numeric_limits<double>::max();

	for (auto _ : state)
	{
		// Untimed fill: each thread adds its burst into its own subtree.
		team.run([&](uint32_t thread_index)
			{
				thread_context_t& context = team.context(thread_index);

				bench_joblet_t* joblets = pool.thread_slice(thread_index);

				for (uint32_t index = 0; index < burst_per_thread; ++index)
					tree.add(context, joblets[index], uint32_t(joblet_priority_t::normal));
			});

		check_fast_path(state, team);

		const double seconds = team.run([&](uint32_t thread_index)
			{
				thread_context_t& context = team.context(thread_index);

				uint64_t count = 0;
				uint64_t num_missed = 0;

				// Include the empty-confirmation retry budget inside the timed region.
				// The cost to confirm an empty tree is part of the burst drain cost; each hit resets the counter.
				for (uint32_t attempt = 0; attempt < k_max_drain_attempts; )
				{
					if (tree.try_remove(context) != nullptr)
					{
						++count;
						attempt = 0;
					}
					else
					{
						++num_missed;
						++attempt;
					}
				}

				removed_by_thread[thread_index] += count;
				missed_by_thread[thread_index] += num_missed;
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

	// Best drain duration in microseconds. Reports the true floor without per-item division.
	state.counters["drain_us"] = best_drain_seconds * 1.0e6;
	state.counters["thread_cv"] = coefficient_of_variation(removed_by_thread.data(), num_threads);

	// Share of failed attempts; dominates small bursts due to the fixed empty-confirmation tail.
	state.counters["miss_pct"] = miss_percentage(missed_by_thread, removed_by_thread);

	report_barrier_parks(state, team);
	accumulator.report(state);
}

static void register_burst_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	// Cap bursts at 2048 per thread (half a subtree) to stay clear of borrow/evict paths.
	// Small bursts (8 per thread) model end-of-frame job tails.
	for (int64_t burst : { 8, 64, 512, 2048 })
	{
		for (int64_t num_threads = 1; num_threads <= max_threads; ++num_threads)
			bench->Args({ num_threads, burst });
	}

	bench->ArgNames({ "threads", "burst" });
	bench->UseManualTime();
}

BENCHMARK(bm_scaling_burst)->Apply(register_burst_sweep);
