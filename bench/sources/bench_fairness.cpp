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

#include "bench_steal_policy.h"
#include "bench_utils.h"

#include <chrono>
#include <memory>
#include <vector>

using namespace joblet;
using namespace joblet_bench;

// Number of joblets resident per thread for the whole run.
//
// Each thread adds only into its own subtree (4096 entries). A flat population of 8192
// (as in Work Contracts) overflows one subtree at low thread counts. A per-thread count
// keeps the total in the same range at high thread counts and stays on the fast path at
// low thread counts. It also leaves headroom before the borrow path.
static constexpr uint32_t k_population_per_thread = 1024;

// bench_utils.h defines the window duration, deadline check interval, and starvation budget.
// Google Benchmark prefers many short iterations, so each window is short and the counts
// accumulate across all iterations for steady variation coefficients.

// Maximum number of joblets a thread holds out of the tree at once.
static constexpr uint32_t k_max_inflight = 64;

//////////////////////////////////////////////////////////////////////////

// Measures task and thread fairness over a fixed resident population.
//
// Each thread removes a joblet and adds one back, so work in the tree stays constant.
// Threads run for a fixed wall-clock window. A fixed operation count forces thread_cv
// to zero, so a time window is required.
//
// Counters:
//  * coverage_failure_pct: share of joblets that no thread serves. Read this counter first,
//    because a low task_cv over a subset hides starvation.
//  * task_cv: spread of service counts across joblets.
//  * thread_cv: spread of operation counts across threads.
//
// The inflight argument sets how many joblets a thread holds out of the tree before it
// adds the oldest joblet back:
//  * At 1, a thread adds the joblet back immediately. The allocation hint reuses the freed
//    slot, so the joblet returns to the same leaf bit.
//  * At 64, other adds reuse the freed slot before the joblet returns, so identities rotate.
//
// The tree does not guarantee FIFO order or fairness. These rows measure the actual spread.
static void bm_fairness(benchmark::State& state)
{
	const uint32_t num_threads = uint32_t(state.range(0));
	const uint32_t weight = uint32_t(state.range(1));
	const uint32_t num_inflight = uint32_t(state.range(2));
	const uint32_t population = num_threads * k_population_per_thread;

	tree_t tree(num_threads);

	worker_team_t team(num_threads, &tree);

	// Use one flat array so each joblet has a unique index across all threads for service counts.
	std::unique_ptr<bench_joblet_t[]> joblets(new bench_joblet_t[population]);

	// Keep service counts per thread and merge them after the last window.
	// A shared array causes cache-line contention across threads during the timed window.
	std::vector<std::vector<uint64_t>> service_counts(num_threads, std::vector<uint64_t>(population, 0));
	std::vector<uint64_t> ops_by_thread(num_threads, 0);

	bench_accumulator_t accumulator;
	std::atomic<bool> starved{ false };
	uint64_t previous_total_ops = 0;

	// Seed the population round-robin so joblets start spread across all subtrees.
	team.run([&](uint32_t thread_index)
		{
			thread_context_t& context = team.context(thread_index);

			for (uint32_t index = thread_index; index < population; index += num_threads)
				tree.add(context, joblets[index], uint32_t(joblet_priority_t::normal));
		});

	check_fast_path(state, team);

	for (auto _ : state)
	{
		const double seconds = team.run([&](uint32_t thread_index)
			{
				thread_context_t& context = team.context(thread_index);

				uint64_t* counts = service_counts[thread_index].data();
				const bench_clock_t::time_point deadline = team.deadline();

				// Fill the inflight window inside the timed region.
				// Its one-time cost of num_inflight removals is negligible next to the loop below.
				bench_joblet_t* inflight[k_max_inflight] = {};
				uint32_t cursor = 0;
				uint64_t num_ops = 0;

				const auto take = [&]() -> bench_joblet_t*
					{
						for (uint32_t attempt = 0; attempt < k_max_starvation_attempts; ++attempt)
						{
							joblet_t* removed = tree.try_remove(context);
							if (removed != nullptr)
								return to_bench_joblet<bench_joblet_t>(removed);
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
						// Return the oldest joblet and take a new one to keep the inflight depth constant.
						bench_joblet_t* joblet = inflight[cursor];

						counts[joblet - joblets.get()] += 1;

						joblet->dispatch();

						spin(weight);

						tree.add(context, *joblet, uint32_t(joblet_priority_t::normal));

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

				// Return all inflight joblets so the population is whole for the next iteration.
				for (uint32_t index = 0; index < num_inflight; ++index)
					tree.add(context, *inflight[index], uint32_t(joblet_priority_t::normal));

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

	// Merge per-thread counts after all worker threads stop.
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

	check_fast_path(state, team);
	drain_tree(state, team);

	report_barrier_parks(state, team);
	accumulator.report(state);
}

static void register_fairness_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	// Sweep one thread as the uncontended baseline, then half and all performance cores,
	// at zero weight (maximum contention) and light weight.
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

BENCHMARK(bm_fairness)->Apply(register_fairness_sweep);

//////////////////////////////////////////////////////////////////////////

// Reports how the population partitions across threads with two counters.
//
// Each joblet belongs to the thread that serves it most often.
// affinity_pct is the mean share of services from each joblet's top thread.
// Read affinity_pct first: 100 means strict ownership, while 100/threads means
// equal service by all threads and owner_cv only reflects tie breaks.
//
// Together they separate selection defects from partition imbalance: a high task_cv
// with even ownership indicates a selection defect, while uneven ownership explains it.
static void report_partition(benchmark::State& state, const std::vector<std::vector<uint64_t>>& service_counts,
	uint32_t num_threads, uint32_t population)
{
	std::vector<uint64_t> num_owned(num_threads, 0);
	double total_affinity = 0.0;
	uint32_t num_serviced = 0;

	for (uint32_t index = 0; index < population; ++index)
	{
		uint64_t best_count = 0;
		uint64_t total_count = 0;
		uint32_t best_thread = 0;

		for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
		{
			const uint64_t count = service_counts[thread_index][index];

			total_count += count;

			if (count > best_count)
			{
				best_count = count;
				best_thread = thread_index;
			}
		}

		if (total_count == 0)
			continue;	// Skip unserviced joblets; coverage_failure_pct reports them.

		num_owned[best_thread] += 1;
		total_affinity += double(best_count) / double(total_count);
		++num_serviced;
	}

	state.counters["affinity_pct"] = num_serviced != 0 ? (100.0 * total_affinity) / double(num_serviced) : 0.0;
	state.counters["owner_cv"] = coefficient_of_variation(num_owned.data(), num_threads);
}

// Measures fairness down to a population that fits inside one leaf (64 joblets).
//
// At 64 joblets per thread, the free-entry and work caches handle every add and removal
// without leaf mask refills. Both hints move inside one leaf, so only the lowest lane of
// the descent bias advances.
//
// resident is per thread for the same reason as bm_fairness: each thread adds only to its
// own subtree. The round-robin seed gives every thread an equal initial share, unlike
// bm_fairness_one_subtree where one thread fills a single subtree.
static void bm_fairness_resident(benchmark::State& state)
{
	const uint32_t num_threads = uint32_t(state.range(0));
	const uint32_t resident = uint32_t(state.range(1));
	const uint32_t num_inflight = uint32_t(state.range(2));
	const uint32_t population = num_threads * resident;

	tree_t tree(num_threads);

	worker_team_t team(num_threads, &tree);

	std::unique_ptr<bench_joblet_t[]> joblets(new bench_joblet_t[population]);

	std::vector<std::vector<uint64_t>> service_counts(num_threads, std::vector<uint64_t>(population, 0));
	std::vector<uint64_t> ops_by_thread(num_threads, 0);

	bench_accumulator_t accumulator;
	std::atomic<bool> starved{ false };
	uint64_t previous_total_ops = 0;

	team.run([&](uint32_t thread_index)
		{
			thread_context_t& context = team.context(thread_index);

			for (uint32_t index = thread_index; index < population; index += num_threads)
				tree.add(context, joblets[index], uint32_t(joblet_priority_t::normal));
		});

	check_fast_path(state, team);

	for (auto _ : state)
	{
		const double seconds = team.run([&](uint32_t thread_index)
			{
				thread_context_t& context = team.context(thread_index);

				uint64_t* counts = service_counts[thread_index].data();
				const bench_clock_t::time_point deadline = team.deadline();

				bench_joblet_t* inflight[k_max_inflight] = {};
				uint32_t cursor = 0;
				uint64_t num_ops = 0;

				const auto take = [&]() -> bench_joblet_t*
					{
						for (uint32_t attempt = 0; attempt < k_max_starvation_attempts; ++attempt)
						{
							joblet_t* removed = tree.try_remove(context);
							if (removed != nullptr)
								return to_bench_joblet<bench_joblet_t>(removed);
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

						tree.add(context, *joblet, uint32_t(joblet_priority_t::normal));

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

				for (uint32_t index = 0; index < num_inflight; ++index)
					tree.add(context, *inflight[index], uint32_t(joblet_priority_t::normal));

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
	report_partition(state, service_counts, num_threads, population);
	state.counters["coverage_failure_pct"] = (100.0 * double(num_never_serviced)) / double(population);

	check_fast_path(state, team);
	drain_tree(state, team);

	report_barrier_parks(state, team);
	accumulator.report(state);
}

static void register_fairness_resident_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	// 8 and 64 fit inside one leaf; 1024 matches bm_fairness as the control.
	// At 64 per thread, each thread fills one leaf and the leaf lane of the bias never moves.
	for (int64_t num_inflight : { int64_t(1), int64_t(4) })
	{
		for (int64_t resident : { int64_t(8), int64_t(64), int64_t(1024) })
		{
			for (int64_t num_threads : { int64_t(1), max_threads / 2, max_threads })
			{
				if (num_threads >= 1)
					bench->Args({ num_threads, resident, num_inflight });
			}
		}
	}

	bench->ArgNames({ "threads", "resident", "inflight" });
	bench->UseManualTime();
}

BENCHMARK(bm_fairness_resident)->Apply(register_fairness_resident_sweep);

//////////////////////////////////////////////////////////////////////////

// Measures fairness when one thread seeds the whole population into one subtree.
//
// Every other thread must steal work and adds each stolen joblet back into its own subtree.
// Steals therefore determine the final partition, which owner_cv reports.
//
// Control axes:
//  * population: 64 fits in one leaf (cache-only path); 2048 spans 32 leaves (refill path).
//  * subtrees: one per thread lets steals migrate joblets; one total forces all threads to
//    alias subtree 0 and publish back into the initial leaf.
//
// is_masked, is_timed, and steal_setup apply only to the steal rows (see bench_steal_policy.h).
// has_data is a template parameter so non-data rows pay no branch cost in the hot loop.
template<bool is_masked = false, bool is_timed = false, bool has_data = false>
static void run_fairness_one_subtree(benchmark::State& state, uint32_t num_threads, uint32_t num_inflight, uint32_t population,
	uint32_t num_subtrees, const steal_setup_t* steal_setup = nullptr, uint32_t joblet_bytes = 0)
{
	tree_t tree(num_subtrees);

	// Align each joblet buffer to a page boundary and separate buffers by one untouched page.
	// The guard page stops the hardware prefetcher from reads into the next buffer (without
	// it, Zen+ runs 1.4x to 5.0x slower with up to 1.9x variance).
	static constexpr uint32_t k_line_words = 64 / sizeof(uint64_t);
	static constexpr size_t k_page_words = 4096 / sizeof(uint64_t);
	const size_t joblet_words = joblet_bytes / sizeof(uint64_t);
	const size_t joblet_stride_words = joblet_words + k_page_words;
	std::unique_ptr<uint64_t[]> data_storage;
	uint64_t* data = nullptr;

	if constexpr (has_data)
	{
		data_storage.reset(new uint64_t[size_t(population) * joblet_stride_words + k_page_words]);
		data = reinterpret_cast<uint64_t*>(align_to(reinterpret_cast<uintptr_t>(data_storage.get()), uintptr_t(4096)));
	}

	worker_team_t team(num_threads, &tree);

	std::unique_ptr<bench_joblet_t[]> joblets(new bench_joblet_t[population]);

	std::vector<std::vector<uint64_t>> service_counts(num_threads, std::vector<uint64_t>(population, 0));
	std::vector<uint64_t> ops_by_thread(num_threads, 0);

	bench_accumulator_t accumulator;
	std::atomic<bool> starved{ false };
	uint64_t previous_total_ops = 0;

	// Thread 0 adds all joblets into its own subtree and initializes their data buffers.
	team.run([&](uint32_t thread_index)
		{
			if (thread_index != 0)
				return;

			thread_context_t& context = team.context(thread_index);

			if constexpr (has_data)
			{
				for (size_t word = 0; word < size_t(population) * joblet_stride_words; word += k_line_words)
					data[word] = 0;
			}

			for (uint32_t index = 0; index < population; ++index)
				tree.add(context, joblets[index], uint32_t(joblet_priority_t::normal));
		});

	check_fast_path(state, team);

	for (auto _ : state)
	{
		const double seconds = team.run([&](uint32_t thread_index)
			{
				thread_context_t& context = team.context(thread_index);
				auto policy = make_steal_policy<is_masked, is_timed>(tree, context, steal_setup, thread_index);

				uint64_t* counts = service_counts[thread_index].data();
				const bench_clock_t::time_point deadline = team.deadline();

				bench_joblet_t* inflight[k_max_inflight] = {};
				uint32_t cursor = 0;
				uint64_t num_ops = 0;

				const auto take = [&]() -> bench_joblet_t*
					{
						for (uint32_t attempt = 0; attempt < k_max_starvation_attempts; ++attempt)
						{
							joblet_t* removed = policy.try_acquire();
							if (removed != nullptr)
								return to_bench_joblet<bench_joblet_t>(removed);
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

						if constexpr (has_data)
						{
							uint64_t* buffer = data + size_t(joblet - joblets.get()) * joblet_stride_words;

							for (size_t word = 0; word < joblet_words; word += k_line_words)
								buffer[word] += 1;
						}

						tree.add(context, *joblet, uint32_t(joblet_priority_t::normal));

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

				for (uint32_t index = 0; index < num_inflight; ++index)
					tree.add(context, *inflight[index], uint32_t(joblet_priority_t::normal));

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
	report_partition(state, service_counts, num_threads, population);
	state.counters["coverage_failure_pct"] = (100.0 * double(num_never_serviced)) / double(population);

	check_fast_path(state, team);
	drain_tree(state, team);

	report_barrier_parks(state, team);
	accumulator.report(state);
}

static void bm_fairness_one_subtree(benchmark::State& state)
{
	run_fairness_one_subtree(state, uint32_t(state.range(0)), uint32_t(state.range(1)), uint32_t(state.range(2)), uint32_t(state.range(3)));
}

static void register_fairness_one_subtree_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	for (int64_t num_inflight : { int64_t(1), int64_t(4) })
	{
		for (int64_t population : { int64_t(tree_t::k_num_joblets_per_leaf_node), int64_t(2048) })
		{
			for (int64_t num_threads : { int64_t(1), max_threads / 2, max_threads })
			{
				if (num_threads < 1)
					continue;

				// Skip points where total inflight joblets exceed the fixed population, which forces starvation.
				if (num_threads * num_inflight > population)
					continue;

				// Test one subtree per thread, then one shared subtree to keep the population in its initial leaf.
				bench->Args({ num_threads, num_inflight, population, num_threads });
				bench->Args({ num_threads, num_inflight, population, int64_t(1) });
			}
		}
	}

	bench->ArgNames({ "threads", "inflight", "population", "subtrees" });
	bench->UseManualTime();
}

BENCHMARK(bm_fairness_one_subtree)->Apply(register_fairness_one_subtree_sweep);

//////////////////////////////////////////////////////////////////////////

// Measures bm_fairness_one_subtree under the steal policies from bench_steal_policy.h.
//
// Worker 0 seeds the whole population, so every other worker acquires its share through steals.
// A policy that delays steals can skew ownership and service spread, so read task_cv,
// coverage_failure_pct, and owner_cv beside throughput.
//
// Uses one subtree per worker and omits steal mask 0, because a zero mask blocks all steals
// and forces every worker except worker 0 to starve. Compare each arm against every_subtree.
static void bm_fairness_steal(benchmark::State& state)
{
	const uint32_t num_threads = uint32_t(state.range(0));
	const uint32_t num_inflight = uint32_t(state.range(1));
	const uint32_t population = uint32_t(state.range(2));
	const steal_arm_t arm = steal_arm_t(uint32_t(state.range(3)));
	const uint64_t widen = uint64_t(state.range(4));

	if (arm == steal_arm_t::none)
	{
		run_fairness_one_subtree(state, num_threads, num_inflight, population, num_threads);
		return;
	}

	steal_setup_t steal_setup;
	if (!build_steal_setup(state, arm, widen, num_threads, steal_setup))
		return;

	if (is_timed_steal_arm(arm))
		run_fairness_one_subtree<true, true>(state, num_threads, num_inflight, population, num_threads, &steal_setup);
	else
		run_fairness_one_subtree<true, false>(state, num_threads, num_inflight, population, num_threads, &steal_setup);
}

static void register_fairness_steal_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	for (int64_t num_inflight : { int64_t(1), int64_t(4) })
	{
		for (int64_t population : { int64_t(tree_t::k_num_joblets_per_leaf_node), int64_t(2048) })
		{
			for (int64_t num_threads : { max_threads / 2, max_threads })
			{
				// Skip points where total inflight joblets exceed the population.
				if (num_threads < 2 || num_threads * num_inflight > population)
					continue;

				register_steal_columns(bench, { num_threads, num_inflight, population }, false);
			}
		}
	}

	bench->ArgNames({ "threads", "inflight", "population", "steal", "widen" });
	bench->UseManualTime();
}

BENCHMARK(bm_fairness_steal)->Apply(register_fairness_steal_sweep);

// Measures bm_fairness_steal when each joblet owns a buffer of joblet_kb bytes.
//
// Worker 0 initializes all buffers during setup, so initial steals pull cache lines from
// worker 0's core. Each thief then keeps its captured joblets and their lines stay local.
// 4 KB and 16 KB per joblet total 256 KB and 1 MB at population 64, or 8 MB and 32 MB at 2048.
// joblet_kb 0 is the control. This row omits steal mask 0 for the same reason as bm_fairness_steal.
static void bm_fairness_steal_data(benchmark::State& state)
{
	const uint32_t num_threads = uint32_t(state.range(0));
	const uint32_t num_inflight = uint32_t(state.range(1));
	const uint32_t population = uint32_t(state.range(2));
	const uint32_t joblet_bytes = uint32_t(state.range(3)) * 1024;
	const steal_arm_t arm = steal_arm_t(uint32_t(state.range(4)));
	const uint64_t widen = uint64_t(state.range(5));

	steal_setup_t steal_setup;
	if (!build_steal_setup(state, arm, widen, num_threads, steal_setup))
		return;

	const steal_setup_t* setup = arm == steal_arm_t::none ? nullptr : &steal_setup;

	if (joblet_bytes == 0)
	{
		if (arm == steal_arm_t::none)
			run_fairness_one_subtree(state, num_threads, num_inflight, population, num_threads);
		else if (is_timed_steal_arm(arm))
			run_fairness_one_subtree<true, true>(state, num_threads, num_inflight, population, num_threads, setup);
		else
			run_fairness_one_subtree<true, false>(state, num_threads, num_inflight, population, num_threads, setup);
	}
	else
	{
		if (arm == steal_arm_t::none)
			run_fairness_one_subtree<false, false, true>(state, num_threads, num_inflight, population, num_threads, nullptr, joblet_bytes);
		else if (is_timed_steal_arm(arm))
			run_fairness_one_subtree<true, true, true>(state, num_threads, num_inflight, population, num_threads, setup, joblet_bytes);
		else
			run_fairness_one_subtree<true, false, true>(state, num_threads, num_inflight, population, num_threads, setup, joblet_bytes);
	}
}

static void register_fairness_steal_data_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	for (int64_t num_inflight : { int64_t(1), int64_t(4) })
	{
		for (int64_t population : { int64_t(tree_t::k_num_joblets_per_leaf_node), int64_t(2048) })
		{
			for (int64_t joblet_kb : { int64_t(0), int64_t(4), int64_t(16) })
			{
				for (int64_t num_threads : { max_threads / 2, max_threads })
				{
					// Skip points where total inflight joblets exceed the population.
					if (num_threads < 2 || num_threads * num_inflight > population)
						continue;

					register_steal_data_columns(bench, { num_threads, num_inflight, population, joblet_kb }, false);
				}
			}
		}
	}

	bench->ArgNames({ "threads", "inflight", "population", "joblet_kb", "steal", "widen" });
	bench->UseManualTime();
}

BENCHMARK(bm_fairness_steal_data)->Apply(register_fairness_steal_data_sweep);
