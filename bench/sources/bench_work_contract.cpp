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

// Comparison benchmarks against Work Contracts inside this harness so batch size, timers, and
// worker threads match the joblet suite. Compiles out unless JOBLET_BENCH_COMPARE_WC is defined
// via make.py -compare_wc.
//
// Operation work differs between the two libraries:
//  - schedule() sets a contract signal through an indirect call, unlike joblet_tree_add.
//  - execute_next_contract() selects a signal, clears it, and invokes the work function, whereas
//    joblet_tree_try_remove returns a pointer and leaves dispatch to the caller. Empty contract
//    bodies keep that difference to one indirect call.

#if defined(JOBLET_BENCH_COMPARE_WC)

#include "bench_utils.h"

#include <library/signal_tree/signal_set.h>
#include <library/work_contract/work_contract_group.h>
#include <library/work_contract/work_contract_shared_state.h>
#include <library/work_contract/work_contract_this.h>

#include <cstddef>
#include <vector>

using namespace joblet_bench;

// Matches the retry drain budget in bench_scaling.cpp.
static constexpr uint32_t k_max_drain_attempts = 64;

namespace
{
	// Sweeps four exact subtree capacities (64, 512, 2048, 8192). Work Contracts' own driver runs
	// 64 (minimum latency) and 512 (default). Because a group holds ceil(capacity / signals_per_subtree)
	// trees, deeper trees cost more per set and select, while shallower trees add more trees to scan
	// on an empty select. All four sizes divide the benchmark capacities evenly.
	template<std::size_t signals_per_subtree>
	using group_t = bcpp::concurrency::work_contract_group<signals_per_subtree>;

	// Empty callable so the benchmark isolates scheduler overhead.
	constexpr auto k_empty_contract = []() noexcept {};

	// Bare signal_set under work_contract_group, mapped from capacity to subtree depth.
	template<std::size_t signals_per_subtree>
	using signal_set_t = bcpp::concurrency::signal_set<bcpp::concurrency::subtree_depth_v<signals_per_subtree>>;

	//////////////////////////////////////////////////////////////////////////
	// Published chart configuration
	//
	// Each benchmark takes a chart_shape template parameter for a fifth arm that matches Work
	// Contracts' published scalability chart: signal_set<0> (64 signals per tree) with 262144 total
	// slots (4096 independent trees) and 65536 active signals (25% fill).
	//
	// This configuration minimizes thread contention across 4096 trees, but maximizes the number of
	// trees that an empty select must scan.

	// Matches Work Contracts' signal_tree_benchmark/throughput_benchmark.h: 1 << 16 active signals
	// at sparsity factor 4 (262144 slots, 25% fill).
	static constexpr uint64_t k_chart_active_signals = 1ull << 16;
	static constexpr uint64_t k_chart_sparsity_factor = 4;
	static constexpr uint64_t k_chart_capacity = k_chart_active_signals * k_chart_sparsity_factor;

	// Matches Work Contracts' signal_tree_size = 0 (64 signals per subtree).
	static constexpr std::size_t k_chart_signals_per_subtree = 64;

	// Default population for chart_shape arms where population is not fixed by the benchmark.
	static constexpr uint64_t k_chart_population = k_chart_active_signals;

	// Reproduces Work Contracts' strided signal placement: one signal per bucket of four at a
	// cycled offset.
	inline uint64_t chart_signal_at(uint64_t index)
	{
		const uint64_t bucket = index * k_chart_sparsity_factor;
		const uint64_t offset = (index * 17ull) % k_chart_sparsity_factor;

		return bucket + offset;
	}

	// Returns the signal ID for bare signal_set benchmarks. work_contract_group assigns its own
	// contract IDs internally, so contract-level chart arms inherit capacity without this placement.
	inline bcpp::concurrency::signal_id signal_at(bool chart_shape, uint64_t index)
	{
		return bcpp::concurrency::signal_id{ chart_shape ? chart_signal_at(index) : index };
	}
}

//////////////////////////////////////////////////////////////////////////
// Bare signal_set benchmarks
//
// signal_set is the tree structure underneath work_contract_group without contract state or
// callable dispatch. These two rows compare directly against joblet's bm_add and bm_remove_hit.

// Measures bare signal_set::set(), as the counterpart to bm_add.
template<std::size_t signals_per_subtree, bool chart_shape = false>
static void bm_wc_set(benchmark::State& state)
{
	const uint64_t capacity = chart_shape ? k_chart_capacity : k_num_joblets_per_subtree;
	const uint64_t population = chart_shape ? k_chart_population : k_batch_size;

	signal_set_t<signals_per_subtree> signals(capacity);

	worker_team_t team(1);
	bench_accumulator_t accumulator;

	for (auto _ : state)
	{
		double seconds = 0.0;

		team.run([&](uint32_t)
			{
				const bench_clock_t::time_point start = bench_clock_t::now();

				for (uint64_t index = 0; index < population; ++index)
					benchmark::DoNotOptimize(signals.set(signal_at(chart_shape, index)));

				const bench_clock_t::time_point end = bench_clock_t::now();
				seconds = elapsed_seconds(start, end);
			});

		state.SetIterationTime(seconds);
		accumulator.add(seconds, population);

		// Clear signals outside the timer.
		team.run([&](uint32_t)
			{
				bcpp::concurrency::signal_id hint;
				while (signals.select(hint).valid())
					;
			});
	}

	accumulator.report(state);
}

BENCHMARK(bm_wc_set<64>)->UseManualTime()->Name("bm_wc_set/subtree:64");
BENCHMARK(bm_wc_set<512>)->UseManualTime()->Name("bm_wc_set/subtree:512");
BENCHMARK(bm_wc_set<2048>)->UseManualTime()->Name("bm_wc_set/subtree:2048");
BENCHMARK(bm_wc_set<8192>)->UseManualTime()->Name("bm_wc_set/subtree:8192");
BENCHMARK(bm_wc_set<k_chart_signals_per_subtree, true>)->UseManualTime()->Name("bm_wc_set/chart/subtree:64");

// Measures bare signal_set::select() on a populated set, as the counterpart to bm_remove_hit.
template<std::size_t signals_per_subtree, bool chart_shape = false>
static void bm_wc_select_hit(benchmark::State& state)
{
	const uint64_t capacity = chart_shape ? k_chart_capacity : k_num_joblets_per_subtree;
	const uint64_t population = chart_shape ? k_chart_population : k_batch_size;

	signal_set_t<signals_per_subtree> signals(capacity);

	worker_team_t team(1);
	bench_accumulator_t accumulator;

	for (auto _ : state)
	{
		team.run([&](uint32_t)
			{
				for (uint64_t index = 0; index < population; ++index)
					signals.set(signal_at(chart_shape, index));
			});

		double seconds = 0.0;
		uint64_t num_selected = 0;

		team.run([&](uint32_t)
			{
				bcpp::concurrency::signal_id hint;

				const bench_clock_t::time_point start = bench_clock_t::now();

				uint64_t count = 0;
				while (signals.select(hint).valid())
					++count;

				const bench_clock_t::time_point end = bench_clock_t::now();
				seconds = elapsed_seconds(start, end);
				num_selected = count;
			});

		state.SetIterationTime(seconds);
		accumulator.add(seconds, num_selected);
	}

	accumulator.report(state);
}

BENCHMARK(bm_wc_select_hit<64>)->UseManualTime()->Name("bm_wc_select_hit/subtree:64");
BENCHMARK(bm_wc_select_hit<512>)->UseManualTime()->Name("bm_wc_select_hit/subtree:512");
BENCHMARK(bm_wc_select_hit<2048>)->UseManualTime()->Name("bm_wc_select_hit/subtree:2048");
BENCHMARK(bm_wc_select_hit<8192>)->UseManualTime()->Name("bm_wc_select_hit/subtree:8192");
BENCHMARK(bm_wc_select_hit<k_chart_signals_per_subtree, true>)->UseManualTime()->Name("bm_wc_select_hit/chart/subtree:64");

//////////////////////////////////////////////////////////////////////////

// Measures work_contract::schedule(), as the counterpart to bm_add.
// Contract-level chart arms keep chart capacity but use group-assigned contract IDs.
template<std::size_t signals_per_subtree, bool chart_shape = false>
static void bm_wc_schedule(benchmark::State& state)
{
	const uint64_t capacity = chart_shape ? k_chart_capacity : k_num_joblets_per_subtree;
	const uint64_t population = chart_shape ? k_chart_population : k_batch_size;

	group_t<signals_per_subtree> group({ .capacity_ = capacity });

	worker_team_t team(1);
	bench_accumulator_t accumulator;

	std::vector<bcpp::concurrency::work_contract> contracts;
	contracts.reserve(population);
	for (uint64_t index = 0; index < population; ++index)
		contracts.push_back(group.create_contract(k_empty_contract));

	for (auto _ : state)
	{
		double seconds = 0.0;

		team.run([&](uint32_t)
			{
				const bench_clock_t::time_point start = bench_clock_t::now();

				for (uint64_t index = 0; index < population; ++index)
					contracts[index].schedule();

				const bench_clock_t::time_point end = bench_clock_t::now();
				seconds = elapsed_seconds(start, end);
			});

		state.SetIterationTime(seconds);
		accumulator.add(seconds, population);

		// Drain outside the timer.
		team.run([&](uint32_t)
			{
				while (group.execute_next_contract())
					;
			});
	}

	accumulator.report(state);
}

BENCHMARK(bm_wc_schedule<64>)->UseManualTime()->Name("bm_wc_schedule/subtree:64");
BENCHMARK(bm_wc_schedule<512>)->UseManualTime()->Name("bm_wc_schedule/subtree:512");
BENCHMARK(bm_wc_schedule<2048>)->UseManualTime()->Name("bm_wc_schedule/subtree:2048");
BENCHMARK(bm_wc_schedule<8192>)->UseManualTime()->Name("bm_wc_schedule/subtree:8192");
BENCHMARK(bm_wc_schedule<k_chart_signals_per_subtree, true>)->UseManualTime()->Name("bm_wc_schedule/chart/subtree:64");

//////////////////////////////////////////////////////////////////////////

// Measures work_contract_group::execute_next_contract() on a populated group, as the counterpart
// to bm_remove_hit.
template<std::size_t signals_per_subtree, bool chart_shape = false>
static void bm_wc_execute_hit(benchmark::State& state)
{
	const uint64_t capacity = chart_shape ? k_chart_capacity : k_num_joblets_per_subtree;
	const uint64_t population = chart_shape ? k_chart_population : k_batch_size;

	group_t<signals_per_subtree> group({ .capacity_ = capacity });

	worker_team_t team(1);
	bench_accumulator_t accumulator;

	std::vector<bcpp::concurrency::work_contract> contracts;
	contracts.reserve(population);
	for (uint64_t index = 0; index < population; ++index)
		contracts.push_back(group.create_contract(k_empty_contract));

	for (auto _ : state)
	{
		team.run([&](uint32_t)
			{
				for (uint64_t index = 0; index < population; ++index)
					contracts[index].schedule();
			});

		double seconds = 0.0;
		uint64_t num_executed = 0;

		team.run([&](uint32_t)
			{
				const bench_clock_t::time_point start = bench_clock_t::now();

				uint64_t count = 0;
				while (group.execute_next_contract())
					++count;

				const bench_clock_t::time_point end = bench_clock_t::now();
				seconds = elapsed_seconds(start, end);
				num_executed = count;
			});

		state.SetIterationTime(seconds);
		accumulator.add(seconds, num_executed);
	}

	accumulator.report(state);
}

BENCHMARK(bm_wc_execute_hit<64>)->UseManualTime()->Name("bm_wc_execute_hit/subtree:64");
BENCHMARK(bm_wc_execute_hit<512>)->UseManualTime()->Name("bm_wc_execute_hit/subtree:512");
BENCHMARK(bm_wc_execute_hit<2048>)->UseManualTime()->Name("bm_wc_execute_hit/subtree:2048");
BENCHMARK(bm_wc_execute_hit<8192>)->UseManualTime()->Name("bm_wc_execute_hit/subtree:8192");
BENCHMARK(bm_wc_execute_hit<k_chart_signals_per_subtree, true>)->UseManualTime()->Name("bm_wc_execute_hit/chart/subtree:64");

//////////////////////////////////////////////////////////////////////////

// Measures execute_next_contract() on an empty group, as the counterpart to bm_remove_miss.
//
// An empty select scans every subtree in the group, so smaller subtrees cost more per miss. The
// chart arm measures the 4096-tree worst case directly.
template<std::size_t signals_per_subtree, bool chart_shape = false>
static void bm_wc_execute_miss(benchmark::State& state)
{
	const uint64_t capacity = chart_shape ? k_chart_capacity : k_num_joblets_per_subtree;

	group_t<signals_per_subtree> group({ .capacity_ = capacity });

	worker_team_t team(1);
	bench_accumulator_t accumulator;

	for (auto _ : state)
	{
		double seconds = 0.0;

		team.run([&](uint32_t)
			{
				const bench_clock_t::time_point start = bench_clock_t::now();

				for (uint32_t index = 0; index < k_batch_size; ++index)
					benchmark::DoNotOptimize(group.execute_next_contract());

				const bench_clock_t::time_point end = bench_clock_t::now();
				seconds = elapsed_seconds(start, end);
			});

		state.SetIterationTime(seconds);
		accumulator.add(seconds, k_batch_size);
	}

	accumulator.report(state);
}

BENCHMARK(bm_wc_execute_miss<64>)->UseManualTime()->Name("bm_wc_execute_miss/subtree:64");
BENCHMARK(bm_wc_execute_miss<512>)->UseManualTime()->Name("bm_wc_execute_miss/subtree:512");
BENCHMARK(bm_wc_execute_miss<2048>)->UseManualTime()->Name("bm_wc_execute_miss/subtree:2048");
BENCHMARK(bm_wc_execute_miss<8192>)->UseManualTime()->Name("bm_wc_execute_miss/subtree:8192");
BENCHMARK(bm_wc_execute_miss<k_chart_signals_per_subtree, true>)->UseManualTime()->Name("bm_wc_execute_miss/chart/subtree:64");

//////////////////////////////////////////////////////////////////////////

// Measures single-thread schedule and execute back to back with a fixed resident count, as the
// counterpart to bm_add_remove_pair.
template<std::size_t signals_per_subtree, bool chart_shape = false>
static void bm_wc_pair(benchmark::State& state)
{
	const uint32_t num_resident = uint32_t(state.range(0));

	// Keep resident count fixed; chart_shape expands only the group capacity to 4096 trees.
	group_t<signals_per_subtree> group({ .capacity_ = chart_shape ? k_chart_capacity : (num_resident + 1) });

	worker_team_t team(1);
	bench_accumulator_t accumulator;

	std::vector<bcpp::concurrency::work_contract> contracts;
	contracts.reserve(num_resident + 1);
	for (uint32_t index = 0; index < num_resident + 1; ++index)
		contracts.push_back(group.create_contract(k_empty_contract));

	team.run([&](uint32_t)
		{
			for (uint32_t index = 1; index < num_resident + 1; ++index)
				contracts[index].schedule();
		});

	for (auto _ : state)
	{
		double seconds = 0.0;

		team.run([&](uint32_t)
			{
				const bench_clock_t::time_point start = bench_clock_t::now();

				for (uint32_t index = 0; index < k_batch_size; ++index)
				{
					contracts[0].schedule();
					benchmark::DoNotOptimize(group.execute_next_contract());
				}

				const bench_clock_t::time_point end = bench_clock_t::now();
				seconds = elapsed_seconds(start, end);
			});

		state.SetIterationTime(seconds);
		accumulator.add(seconds, k_batch_size);
	}

	accumulator.report(state);
}

// Capacity is at most 64 here, so all four subtree sizes fit in one tree and isolate tree depth
// cost with tree count held fixed.
BENCHMARK(bm_wc_pair<64>)->UseManualTime()->ArgName("resident")->Arg(0)->Arg(63)->Name("bm_wc_pair/subtree:64");
BENCHMARK(bm_wc_pair<512>)->UseManualTime()->ArgName("resident")->Arg(0)->Arg(63)->Name("bm_wc_pair/subtree:512");
BENCHMARK(bm_wc_pair<2048>)->UseManualTime()->ArgName("resident")->Arg(0)->Arg(63)->Name("bm_wc_pair/subtree:2048");
BENCHMARK(bm_wc_pair<8192>)->UseManualTime()->ArgName("resident")->Arg(0)->Arg(63)->Name("bm_wc_pair/subtree:8192");
BENCHMARK(bm_wc_pair<k_chart_signals_per_subtree, true>)->UseManualTime()->ArgName("resident")->Arg(0)->Arg(63)->Name("bm_wc_pair/chart/subtree:64");

//////////////////////////////////////////////////////////////////////////

// Measures single-thread create, schedule, execute, and release per pair, as the counterpart to
// bm_add_remove_pair.
//
// Unlike bm_wc_pair (which reuses one pre-allocated contract), this benchmark includes contract
// slot allocation and release to match joblet's per-operation entry allocation. create_contract()
// reserves a slot from the available signal tree, and contract destruction schedules a release
// that requires a second execute_next_contract() call to return the slot.
template<std::size_t signals_per_subtree, bool chart_shape = false>
static void bm_wc_create_pair(benchmark::State& state)
{
	const uint32_t num_resident = uint32_t(state.range(0));

	// Keep resident count fixed; chart_shape expands only group capacity to 4096 trees.
	group_t<signals_per_subtree> group({ .capacity_ = chart_shape ? k_chart_capacity : (num_resident + 1) });

	worker_team_t team(1);
	bench_accumulator_t accumulator;

	// Create resident contracts without schedule() so execute_next_contract() targets only the
	// transient contract and its release. The resident count varies how full the available set is.
	std::vector<bcpp::concurrency::work_contract> contracts;
	contracts.reserve(num_resident);
	for (uint32_t index = 0; index < num_resident; ++index)
		contracts.push_back(group.create_contract(k_empty_contract));

	bool exhausted = false;

	for (auto _ : state)
	{
		double seconds = 0.0;

		team.run([&](uint32_t)
			{
				const bench_clock_t::time_point start = bench_clock_t::now();

				for (uint32_t index = 0; index < k_batch_size; ++index)
				{
					{
						bcpp::concurrency::work_contract contract = group.create_contract(k_empty_contract);
						if (!contract) [[unlikely]]
						{
							exhausted = true;
							break;
						}

						contract.schedule();
						benchmark::DoNotOptimize(group.execute_next_contract());
					}

					// Process the deferred slot release requested by the destructor above.
					benchmark::DoNotOptimize(group.execute_next_contract());
				}

				const bench_clock_t::time_point end = bench_clock_t::now();
				seconds = elapsed_seconds(start, end);
			});

		state.SetIterationTime(seconds);
		accumulator.add(seconds, k_batch_size);
	}

	if (exhausted)
		state.SkipWithError("create_contract came up empty, a release was left unprocessed");

	accumulator.report(state);
}

// All four subtree sizes hold the resident set in one tree, so only depth varies. At subtree:64
// with 63 resident contracts, the tree is full while the transient contract is alive.
BENCHMARK(bm_wc_create_pair<64>)->UseManualTime()->ArgName("resident")->Arg(0)->Arg(63)->Name("bm_wc_create_pair/subtree:64");
BENCHMARK(bm_wc_create_pair<512>)->UseManualTime()->ArgName("resident")->Arg(0)->Arg(63)->Name("bm_wc_create_pair/subtree:512");
BENCHMARK(bm_wc_create_pair<2048>)->UseManualTime()->ArgName("resident")->Arg(0)->Arg(63)->Name("bm_wc_create_pair/subtree:2048");
BENCHMARK(bm_wc_create_pair<8192>)->UseManualTime()->ArgName("resident")->Arg(0)->Arg(63)->Name("bm_wc_create_pair/subtree:8192");
BENCHMARK(bm_wc_create_pair<k_chart_signals_per_subtree, true>)->UseManualTime()->ArgName("resident")->Arg(0)->Arg(63)->Name("bm_wc_create_pair/chart/subtree:64");

//////////////////////////////////////////////////////////////////////////

// Measures Work Contracts' self-re-arm workload inside this harness, as the counterpart to
// bm_scaling_local. Every thread runs over the same wall-clock window so fast threads do not
// spin on a round barrier while others finish.
template<std::size_t signals_per_subtree, bool chart_shape = false>
static void bm_wc_scaling_local(benchmark::State& state)
{
	const uint32_t num_threads = uint32_t(state.range(0));
	const uint32_t weight = uint32_t(state.range(1));

	// Matches Work Contracts' driver population.
	static constexpr uint32_t k_population = 8192;

	// Keep population fixed at k_population so chart_shape varies only the number of trees.
	group_t<signals_per_subtree> group({ .capacity_ = chart_shape ? k_chart_capacity : k_population });

	worker_team_t team(num_threads);
	bench_accumulator_t accumulator;

	std::vector<bcpp::concurrency::work_contract> contracts;
	contracts.reserve(k_population);
	for (uint32_t index = 0; index < k_population; ++index)
		contracts.push_back(group.create_contract([weight]() noexcept
			{
				spin(weight);

				// Re-arm through thread-local this_contract rather than index the shared vector.
				bcpp::concurrency::this_contract::schedule();
			}));

	team.run([&](uint32_t thread_index)
		{
			for (uint32_t index = thread_index; index < k_population; index += num_threads)
				contracts[index].schedule();
		});

	std::vector<uint64_t> ops_by_thread(num_threads, 0);
	uint64_t previous_total_ops = 0;

	for (auto _ : state)
	{
		const double seconds = team.run([&](uint32_t thread_index)
			{
				const bench_clock_t::time_point deadline = team.deadline();
				uint64_t num_ops = 0;

				do
				{
					for (uint32_t op_index = 0; op_index < k_ops_per_deadline_check; ++op_index)
					{
						if (group.execute_next_contract())
							++num_ops;
					}
				} while (bench_clock_t::now() < deadline);

				ops_by_thread[thread_index] += num_ops;
			});

		uint64_t total_ops = 0;
		for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
			total_ops += ops_by_thread[thread_index];

		state.SetIterationTime(seconds);
		accumulator.add(seconds, total_ops - previous_total_ops);
		previous_total_ops = total_ops;
	}

	state.counters["thread_cv"] = coefficient_of_variation(ops_by_thread.data(), num_threads);

	report_barrier_parks(state, team);
	accumulator.report(state);
}

static void register_wc_thread_sweep(benchmark::internal::Benchmark* bench)
{
	// Register single-thread only. In this multi-round barrier harness, Work Contracts' per-thread
	// op counts diverge sharply across threads (thread_cv 0.3 to 1.3), whereas Work Contracts' own
	// single-window driver scales cleanly at thread_cv 0.01. Multi-thread comparisons therefore
	// use their driver directly instead of skewed numbers from this harness.
	for (int64_t weight : { int64_t(0), int64_t(64) })
		bench->Args({ 1, weight });

	bench->ArgNames({ "threads", "weight" });
	bench->UseManualTime();
}

BENCHMARK(bm_wc_scaling_local<64>)->Apply(register_wc_thread_sweep)->Name("bm_wc_scaling_local/subtree:64");
BENCHMARK(bm_wc_scaling_local<512>)->Apply(register_wc_thread_sweep)->Name("bm_wc_scaling_local/subtree:512");
BENCHMARK(bm_wc_scaling_local<2048>)->Apply(register_wc_thread_sweep)->Name("bm_wc_scaling_local/subtree:2048");
BENCHMARK(bm_wc_scaling_local<8192>)->Apply(register_wc_thread_sweep)->Name("bm_wc_scaling_local/subtree:8192");
BENCHMARK(bm_wc_scaling_local<k_chart_signals_per_subtree, true>)->Apply(register_wc_thread_sweep)->Name("bm_wc_scaling_local/chart/subtree:64");

//////////////////////////////////////////////////////////////////////////

// Measures per-batch execution latency distribution for the local re-arm workload, as the
// counterpart to bm_scaling_latency and bm_tbb_q_latency.
//
// Multi-thread sweeps are enabled here because each latency sample is one thread's batch of 64
// consecutive operations rather than a total op sum across threads. thread_cv is still reported
// beside the percentiles to show window balance.
template<std::size_t signals_per_subtree, bool chart_shape = false>
static void bm_wc_latency(benchmark::State& state)
{
	const uint32_t num_threads = uint32_t(state.range(0));
	const uint32_t weight = uint32_t(state.range(1));

	static constexpr uint32_t k_population = 8192;

	group_t<signals_per_subtree> group({ .capacity_ = chart_shape ? k_chart_capacity : k_population });

	worker_team_t team(num_threads);
	bench_accumulator_t accumulator;

	std::vector<bcpp::concurrency::work_contract> contracts;
	contracts.reserve(k_population);
	for (uint32_t index = 0; index < k_population; ++index)
		contracts.push_back(group.create_contract([weight]() noexcept
			{
				spin(weight);
				bcpp::concurrency::this_contract::schedule();
			}));

	team.run([&](uint32_t thread_index)
		{
			for (uint32_t index = thread_index; index < k_population; index += num_threads)
				contracts[index].schedule();
		});

	// One histogram per thread, merged after the last window to avoid cache-line contention.
	std::vector<latency_histogram_t> histograms(num_threads);

	std::atomic<bool> starved{ false };
	std::vector<uint64_t> ops_by_thread(num_threads, 0);
	uint64_t previous_total_ops = 0;

	for (auto _ : state)
	{
		const double seconds = team.run([&](uint32_t thread_index)
			{
				latency_histogram_t& histogram = histograms[thread_index];

				const bench_clock_t::time_point deadline = team.deadline();
				uint64_t num_ops = 0;

				bench_clock_t::time_point batch_start = bench_clock_t::now();

				do
				{
					for (uint32_t op_index = 0; op_index < k_latency_batch_size; ++op_index)
					{
						// Retry on empty select so every batch times exactly k_latency_batch_size ops.
						for (uint32_t attempt = 0; !group.execute_next_contract(); ++attempt)
						{
							if (attempt >= k_max_starvation_attempts) [[unlikely]]
							{
								starved.store(true, std::memory_order_relaxed);
								return;
							}
						}
					}

					const bench_clock_t::time_point batch_end = bench_clock_t::now();

					const double batch_ns = elapsed_seconds(batch_start, batch_end) * 1.0e9;
					histogram.add(batch_ns / double(k_latency_batch_size));

					num_ops += k_latency_batch_size;
					batch_start = batch_end;
				} while (batch_start < deadline);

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
		state.SkipWithError("A thread starved, the population is too small for this thread count");

	latency_histogram_t merged;
	for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
		merged.merge(histograms[thread_index]);

	merged.report(state);

	state.counters["thread_cv"] = coefficient_of_variation(ops_by_thread.data(), num_threads);

	report_barrier_parks(state, team);
	accumulator.report(state);
}

static void register_wc_latency_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	// Weight 0 only, as in bm_scaling_latency.
	for (int64_t num_threads = 1; num_threads <= max_threads; ++num_threads)
		bench->Args({ num_threads, 0 });

	bench->ArgNames({ "threads", "weight" });
	bench->UseManualTime();
}

BENCHMARK(bm_wc_latency<512>)->Apply(register_wc_latency_sweep)->Name("bm_wc_latency/subtree:512");
BENCHMARK(bm_wc_latency<k_chart_signals_per_subtree, true>)->Apply(register_wc_latency_sweep)->Name("bm_wc_latency/chart/subtree:64");

//////////////////////////////////////////////////////////////////////////

// Measures burst drain to empty, as the counterpart to bm_scaling_burst and bm_tbb_q_burst.
//
// Contracts do not re-arm themselves, so each drain drives occupancy to zero and exposes the
// empty-scan floor across ceil(capacity / signals_per_subtree) trees. Capacity matches joblet's
// total tree capacity (num_threads subtrees) because a work_contract_group is sized once for peak.
template<std::size_t signals_per_subtree, bool chart_shape = false>
static void bm_wc_burst(benchmark::State& state)
{
	const uint32_t num_threads = uint32_t(state.range(0));
	const uint32_t burst_per_thread = uint32_t(state.range(1));

	// Keep burst size fixed; chart_shape expands only capacity to measure the 4096-tree floor.
	const uint64_t capacity = chart_shape ? k_chart_capacity : (uint64_t(num_threads) * k_num_joblets_per_subtree);
	const uint64_t population = uint64_t(num_threads) * burst_per_thread;

	group_t<signals_per_subtree> group({ .capacity_ = capacity });

	worker_team_t team(num_threads);
	bench_accumulator_t accumulator;

	std::vector<bcpp::concurrency::work_contract> contracts;
	contracts.reserve(population);
	for (uint64_t index = 0; index < population; ++index)
		contracts.push_back(group.create_contract(k_empty_contract));

	std::vector<uint64_t> executed_by_thread(num_threads, 0);
	uint64_t previous_total = 0;
	double best_drain_seconds = std::numeric_limits<double>::max();

	for (auto _ : state)
	{
		// Schedule outside the timer, strided across threads.
		team.run([&](uint32_t thread_index)
			{
				for (uint64_t index = thread_index; index < population; index += num_threads)
					contracts[index].schedule();
			});

		const double seconds = team.run([&](uint32_t thread_index)
			{
				uint64_t count = 0;

				// Use the same confirm-empty retry budget as bm_scaling_burst.
				for (uint32_t attempt = 0; attempt < k_max_drain_attempts; )
				{
					if (group.execute_next_contract())
					{
						++count;
						attempt = 0;
					}
					else
						++attempt;
				}

				executed_by_thread[thread_index] += count;
			});

		uint64_t total = 0;
		for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
			total += executed_by_thread[thread_index];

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
	state.counters["thread_cv"] = coefficient_of_variation(executed_by_thread.data(), num_threads);

	report_barrier_parks(state, team);
	accumulator.report(state);
}

static void register_wc_burst_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	// Multi-thread sweeps are enabled here because bounded drains keep thread_cv low (0.02 to 0.11),
	// unlike the sustained re-arm window in bm_wc_scaling_local. Eight-thread drain times still vary
	// widely across runs, so compare them by order of magnitude rather than rank subtree sizes.
	// Single-thread floors repeat stably and reflect tree count directly.
	//
	// Matches bench_scaling.cpp burst sizes.
	for (int64_t burst : { 8, 64, 512, 2048 })
	{
		for (int64_t num_threads = 1; num_threads <= max_threads; ++num_threads)
			bench->Args({ num_threads, burst });
	}

	bench->ArgNames({ "threads", "burst" });
	bench->UseManualTime();
}

BENCHMARK(bm_wc_burst<64>)->Apply(register_wc_burst_sweep)->Name("bm_wc_burst/subtree:64");
BENCHMARK(bm_wc_burst<512>)->Apply(register_wc_burst_sweep)->Name("bm_wc_burst/subtree:512");
BENCHMARK(bm_wc_burst<2048>)->Apply(register_wc_burst_sweep)->Name("bm_wc_burst/subtree:2048");
BENCHMARK(bm_wc_burst<8192>)->Apply(register_wc_burst_sweep)->Name("bm_wc_burst/subtree:8192");
BENCHMARK(bm_wc_burst<k_chart_signals_per_subtree, true>)->Apply(register_wc_burst_sweep)->Name("bm_wc_burst/chart/subtree:64");

//////////////////////////////////////////////////////////////////////////

// Measures one producer that schedules outside the timer and N consumers that drain inside the
// timer, as the counterpart to bm_scaling_steal.
//
// Work Contracts has no per-thread home subtree; each worker holds a hint into a flat vector of
// trees. The subtree size controls how many trees the consumers spread across.
template<std::size_t signals_per_subtree, bool chart_shape = false>
static void bm_wc_scaling_steal(benchmark::State& state)
{
	const uint32_t num_consumers = uint32_t(state.range(0));
	const uint32_t num_threads = num_consumers + 1;
	static constexpr uint32_t k_producer_thread = 0;
	static constexpr uint32_t k_steal_batch = k_batch_size;

	// Keep batch size fixed; chart_shape spreads the same 2048 contracts across 4096 trees.
	group_t<signals_per_subtree> group({ .capacity_ = chart_shape ? k_chart_capacity : k_steal_batch });

	worker_team_t team(num_threads);
	bench_accumulator_t accumulator;

	std::vector<bcpp::concurrency::work_contract> contracts;
	contracts.reserve(k_steal_batch);
	for (uint32_t index = 0; index < k_steal_batch; ++index)
		contracts.push_back(group.create_contract(k_empty_contract));

	std::vector<uint64_t> num_executed_by_thread(num_threads, 0);

	for (auto _ : state)
	{
		team.run([&](uint32_t thread_index)
			{
				if (thread_index != k_producer_thread)
					return;

				for (uint32_t index = 0; index < k_steal_batch; ++index)
					contracts[index].schedule();
			});

		std::vector<uint64_t> num_executed_this_round(num_threads, 0);

		const double seconds = team.run([&](uint32_t thread_index)
			{
				if (thread_index == k_producer_thread)
					return;

				uint64_t count = 0;

				// Use the same confirm-empty retry budget as bm_scaling_steal.
				for (uint32_t attempt = 0; attempt < k_max_drain_attempts; )
				{
					if (group.execute_next_contract())
					{
						++count;
						attempt = 0;
					}
					else
						++attempt;
				}

				num_executed_this_round[thread_index] = count;
			});

		uint64_t num_executed = 0;
		for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
		{
			num_executed += num_executed_this_round[thread_index];
			num_executed_by_thread[thread_index] += num_executed_this_round[thread_index];
		}

		state.SetIterationTime(seconds);
		accumulator.add(seconds, num_executed);
	}

	// Exclude thread 0 (the producer) so thread_cv reflects consumer balance only.
	state.counters["thread_cv"] = coefficient_of_variation(num_executed_by_thread.data() + 1, num_consumers);

	report_barrier_parks(state, team);
	accumulator.report(state);
}

static void register_wc_consumer_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_consumers = int64_t(num_performance_cores()) - 1;

	for (int64_t num_consumers = 1; num_consumers <= max_consumers; ++num_consumers)
		bench->Arg(num_consumers);

	bench->ArgNames({ "consumers" });
	bench->UseManualTime();
}

BENCHMARK(bm_wc_scaling_steal<64>)->Apply(register_wc_consumer_sweep)->Name("bm_wc_scaling_steal/subtree:64");
BENCHMARK(bm_wc_scaling_steal<512>)->Apply(register_wc_consumer_sweep)->Name("bm_wc_scaling_steal/subtree:512");
BENCHMARK(bm_wc_scaling_steal<2048>)->Apply(register_wc_consumer_sweep)->Name("bm_wc_scaling_steal/subtree:2048");
BENCHMARK(bm_wc_scaling_steal<k_chart_signals_per_subtree, true>)->Apply(register_wc_consumer_sweep)->Name("bm_wc_scaling_steal/chart/subtree:64");

//////////////////////////////////////////////////////////////////////////

// Measures one producer that schedules while N consumers execute inside the timer, as the
// counterpart to bm_scaling_stream. Uses the same shared flow control to hold the same residency
// band. All contracts are pre-created because a scheduled contract cannot be scheduled twice.
template<std::size_t signals_per_subtree, bool chart_shape = false>
static void bm_wc_scaling_stream(benchmark::State& state)
{
	const uint32_t num_consumers = uint32_t(state.range(0));
	const uint32_t weight = uint32_t(state.range(1));
	const uint32_t num_threads = num_consumers + 1;
	static constexpr uint32_t k_producer_thread = 0;

	const uint32_t num_streamed = k_stream_per_consumer * num_consumers;

	// Size the group to hold all distinct contracts in the stream (or chart capacity for chart_shape).
	group_t<signals_per_subtree> group({ .capacity_ = chart_shape ? k_chart_capacity : num_streamed });

	worker_team_t team(num_threads);
	bench_accumulator_t accumulator;

	std::vector<bcpp::concurrency::work_contract> contracts;
	contracts.reserve(num_streamed);
	for (uint32_t index = 0; index < num_streamed; ++index)
		contracts.push_back(group.create_contract(k_empty_contract));

	std::unique_ptr<padded_counter_t[]> num_executed_published(new padded_counter_t[num_threads]);

	std::atomic<bool> producer_done{ false };
	std::atomic<bool> producer_starved{ false };

	std::vector<uint64_t> num_executed_by_thread(num_threads, 0);
	std::vector<uint64_t> num_missed_by_thread(num_threads, 0);
	std::vector<uint64_t> num_executed_this_round(num_threads, 0);

	uint64_t num_stalled_adds = 0;
	uint64_t num_adds = 0;

	for (auto _ : state)
	{
		producer_done.store(false, std::memory_order_relaxed);

		for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
		{
			num_executed_published[thread_index].value.store(0, std::memory_order_relaxed);
			num_executed_this_round[thread_index] = 0;
		}

		const double seconds = team.run([&](uint32_t thread_index)
			{
				if (thread_index == k_producer_thread)
				{
					uint64_t num_added = 0;
					uint64_t num_executed = 0;

					for (uint32_t index = 0; index < num_streamed; ++index)
					{
						if ((num_added - num_executed) >= k_max_resident) [[unlikely]]
						{
							++num_stalled_adds;

							num_executed = wait_for_room(num_executed_published.get(), num_threads, num_added);

							if (num_executed == k_producer_stalled) [[unlikely]]
							{
								producer_starved.store(true, std::memory_order_relaxed);
								break;
							}
						}

						contracts[index].schedule();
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
					if (group.execute_next_contract())
					{
						// Burn payload work here because contracts are empty, as in bm_scaling_stream.
						spin(weight);

						++count;
						attempt = 0;

						num_executed_published[thread_index].value.store(count, std::memory_order_relaxed);
					}
					else
					{
						++num_missed;

						if (producer_done.load(std::memory_order_acquire))
							++attempt;
					}
				}

				num_executed_this_round[thread_index] = count;
				num_missed_by_thread[thread_index] += num_missed;
			});

		if (producer_starved.load(std::memory_order_relaxed)) [[unlikely]]
		{
			state.SkipWithError("The producer never got room, the consumers are not draining");
			break;
		}

		uint64_t num_executed = 0;
		for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
		{
			num_executed += num_executed_this_round[thread_index];
			num_executed_by_thread[thread_index] += num_executed_this_round[thread_index];
		}

		// Verify full drain so no scheduled contract carries over into the next round.
		if (num_executed != num_streamed) [[unlikely]]
		{
			state.SkipWithError("The stream did not fully drain, the confirm empty budget is too small");
			break;
		}

		state.SetIterationTime(seconds);
		accumulator.add(seconds, num_executed);
	}

	// Exclude thread 0 (the producer) so thread_cv reflects consumer balance only.
	state.counters["thread_cv"] = coefficient_of_variation(num_executed_by_thread.data() + 1, num_consumers);
	state.counters["miss_pct"] = miss_percentage(num_missed_by_thread, num_executed_by_thread);
	state.counters["stall_pct"] = num_adds != 0 ? ((100.0 * double(num_stalled_adds)) / double(num_adds)) : 0.0;

	report_barrier_parks(state, team);
	accumulator.report(state);
}

static void register_wc_stream_sweep(benchmark::internal::Benchmark* bench)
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

BENCHMARK(bm_wc_scaling_stream<64>)->Apply(register_wc_stream_sweep)->Name("bm_wc_scaling_stream/subtree:64");
BENCHMARK(bm_wc_scaling_stream<512>)->Apply(register_wc_stream_sweep)->Name("bm_wc_scaling_stream/subtree:512");
BENCHMARK(bm_wc_scaling_stream<2048>)->Apply(register_wc_stream_sweep)->Name("bm_wc_scaling_stream/subtree:2048");
BENCHMARK(bm_wc_scaling_stream<k_chart_signals_per_subtree, true>)->Apply(register_wc_stream_sweep)->Name("bm_wc_scaling_stream/chart/subtree:64");

//////////////////////////////////////////////////////////////////////////
// Published scalability chart replication

// Replicates Work Contracts' published scalability chart inside this harness.
//
// Their chart comes from signal_tree_benchmark and measures bare signal_set<0> (select + set on
// an integer ID) with no contract state or callable dispatch. Report this in its own table rather
// than beside bm_scaling_local, because the per-operation work is not equivalent.
//
// Two harness differences from their driver:
//  - Threads use QoS bias rather than core affinity on macOS, where pthread_setaffinity_np is absent.
//  - Invalid selections are retried and counted rather than passed back to set(), which prevents
//    an out-of-bounds index into the per-signal counter array.
//
// The 2 MB per-thread signal counter array is kept inside the timed loop to match their driver
// and to compute the fairness counters below.
static void bm_wc_signal_chart(benchmark::State& state)
{
	const uint32_t num_threads = uint32_t(state.range(0));

	signal_set_t<k_chart_signals_per_subtree> signals(k_chart_capacity);

	worker_team_t team(num_threads);
	bench_accumulator_t accumulator;

	// Private per-thread selection count arrays merged at the end to avoid cache-line contention.
	std::vector<std::vector<uint64_t>> selected_by_thread(num_threads, std::vector<uint64_t>(k_chart_capacity, 0));
	std::vector<uint64_t> ops_by_thread(num_threads, 0);

	std::atomic<uint64_t> num_empty_selects{ 0 };
	uint64_t previous_total_ops = 0;

	// Seed the active population once outside the timer; each select immediately sets the ID back.
	for (uint64_t index = 0; index < k_chart_active_signals; ++index)
		signals.set(bcpp::concurrency::signal_id{ chart_signal_at(index) });

	for (auto _ : state)
	{
		const double seconds = team.run([&](uint32_t thread_index)
			{
				// Start each thread's hint evenly spaced across capacity, as in their driver.
				bcpp::concurrency::signal_id hint{ uint64_t(thread_index) * (k_chart_capacity / num_threads) };

				uint64_t* selected = selected_by_thread[thread_index].data();

				const bench_clock_t::time_point deadline = team.deadline();
				uint64_t num_ops = 0;
				uint64_t num_empty = 0;

				do
				{
					for (uint32_t op_index = 0; op_index < k_ops_per_deadline_check; ++op_index)
					{
						const bcpp::concurrency::signal_id id = signals.select(hint);

						if (!id.valid()) [[unlikely]]
						{
							++num_empty;
							continue;
						}

						signals.set(id);

						++selected[uint64_t(id)];
						++num_ops;
					}
				} while (bench_clock_t::now() < deadline);

				ops_by_thread[thread_index] += num_ops;

				if (num_empty != 0) [[unlikely]]
					num_empty_selects.fetch_add(num_empty, std::memory_order_relaxed);
			});

		uint64_t total_ops = 0;
		for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
			total_ops += ops_by_thread[thread_index];

		state.SetIterationTime(seconds);
		accumulator.add(seconds, total_ops - previous_total_ops);
		previous_total_ops = total_ops;
	}

	// Compute fairness over active signals only (exclude the 196608 inactive slots that stay zero).
	std::vector<uint64_t> service_counts(k_chart_active_signals, 0);
	uint64_t num_never_selected = 0;

	for (uint64_t index = 0; index < k_chart_active_signals; ++index)
	{
		const uint64_t signal = chart_signal_at(index);

		uint64_t total = 0;
		for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
			total += selected_by_thread[thread_index][signal];

		service_counts[index] = total;

		if (total == 0)
			num_never_selected++;
	}

	state.counters["signal_cv"] = coefficient_of_variation(service_counts.data(), uint32_t(k_chart_active_signals));
	state.counters["thread_cv"] = coefficient_of_variation(ops_by_thread.data(), num_threads);

	// Share of active signals never selected during the run, as in bm_fairness.
	state.counters["coverage_failure_pct"] = 100.0 * double(num_never_selected) / double(k_chart_active_signals);

	state.counters["empty_selects"] = double(num_empty_selects.load(std::memory_order_relaxed));

	report_barrier_parks(state, team);
	accumulator.report(state);
}

static void register_wc_chart_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	for (int64_t num_threads = 1; num_threads <= max_threads; ++num_threads)
		bench->Arg(num_threads);

	bench->ArgNames({ "threads" });
	bench->UseManualTime();
}

BENCHMARK(bm_wc_signal_chart)->Apply(register_wc_chart_sweep);

#endif	// JOBLET_BENCH_COMPARE_WC
