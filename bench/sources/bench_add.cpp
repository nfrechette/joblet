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

using namespace joblet;
using namespace joblet_bench;

// Priority argument matches joblet_priority_t: 0 realtime, 1 high, 2 normal, 3 low.
// One function takes it as an argument so Google Benchmark groups all four priorities together.
static constexpr int64_t k_first_priority = 0;
static constexpr int64_t k_last_priority = int64_t(k_num_priorities) - 1;

//////////////////////////////////////////////////////////////////////////

// Measures a batch of uncontended adds into the worker's own subtree.
// Each add scans for a free entry and writes one leaf, one subtree, and one root mask.
// Because every priority performs the same writes, all four priorities should report equal time.
template<class tree_type>
static void bm_add_body(benchmark::State& state)
{
	const joblet_priority_t priority = joblet_priority_t(uint32_t(state.range(0)));

	tree_type tree(1);

	basic_worker_team_t<tree_type> team(1, &tree);
	joblet_pool_t<compact_joblet_t> pool(1, k_batch_size);
	bench_accumulator_t accumulator;

	for (auto _ : state)
	{
		double seconds = 0.0;

		team.run([&](uint32_t thread_index)
			{
				auto& context = team.context(thread_index);

				compact_joblet_t* joblets = pool.thread_slice(thread_index);

				const bench_clock_t::time_point start = bench_clock_t::now();

				for (uint32_t index = 0; index < k_batch_size; ++index)
					tree.add(context, joblets[index], uint32_t(priority));

				const bench_clock_t::time_point end = bench_clock_t::now();
				seconds = elapsed_seconds(start, end);
			});

		state.SetIterationTime(seconds);
		accumulator.add(seconds, k_batch_size);

		check_fast_path(state, team);
		drain_tree(state, team);
	}

	accumulator.report(state);
}

static void bm_add(benchmark::State& state)
{
	bm_add_body<tree_t>(state);
}

BENCHMARK(bm_add)
	->UseManualTime()
	->ArgName("priority")
	->DenseRange(k_first_priority, k_last_priority);

// Compares the three k_topology settings on one subtree so one filter interleaves all three.
// See docs/benchmarks/topology.md.
BENCHMARK(bm_add_body<single_tree_t>)
	->Name("bm_topology_add/topology:single_subtree")
	->UseManualTime()
	->ArgName("priority")
	->DenseRange(k_first_priority, k_last_priority);

BENCHMARK(bm_add_body<tree_t>)
	->Name("bm_topology_add/topology:single_domain")
	->UseManualTime()
	->ArgName("priority")
	->DenseRange(k_first_priority, k_last_priority);

BENCHMARK(bm_add_body<multi_tree_t>)
	->Name("bm_topology_add/topology:multi_domain")
	->UseManualTime()
	->ArgName("priority")
	->DenseRange(k_first_priority, k_last_priority);

//////////////////////////////////////////////////////////////////////////

// Measures batch add across run lengths, reported per joblet to compare directly with bm_add.
// run:1 is the control: its gap against bm_add/normal shows the batch API overhead with no run.
//
// A leaf holds 64 entries, so runs of 64 or more split across leaves. That split cost is part
// of the measurement for wide fan-outs.
//
// The pointer array is built outside the clock, but the batch call reads it inside the clock.
// That 8-byte pointer read per joblet is part of the API cost.
static void bm_add_batch(benchmark::State& state)
{
	const uint32_t num_joblets_per_run = uint32_t(state.range(0));

	tree_t tree(1);

	worker_team_t team(1, &tree);
	joblet_pool_t<compact_joblet_t> pool(1, k_batch_size);
	bench_accumulator_t accumulator;

	std::vector<joblet_t*> pointers(k_batch_size);

	{
		compact_joblet_t* joblets = pool.thread_slice(0);

		for (uint32_t index = 0; index < k_batch_size; ++index)
			pointers[index] = &joblets[index];
	}

	for (auto _ : state)
	{
		double seconds = 0.0;

		team.run([&](uint32_t thread_index)
			{
				thread_context_t& context = team.context(thread_index);

				const bench_clock_t::time_point start = bench_clock_t::now();

				for (uint32_t index = 0; index < k_batch_size; index += num_joblets_per_run)
					tree.add(context, pointers.data() + index, num_joblets_per_run, uint32_t(joblet_priority_t::normal));

				const bench_clock_t::time_point end = bench_clock_t::now();
				seconds = elapsed_seconds(start, end);
			});

		state.SetIterationTime(seconds);
		accumulator.add(seconds, k_batch_size);

		check_fast_path(state, team);
		drain_tree(state, team);
	}

	accumulator.report(state);
}

// Every run length divides k_batch_size so each arm adds the same total count.
BENCHMARK(bm_add_batch)
	->UseManualTime()
	->ArgName("run")
	->RangeMultiplier(2)
	->Range(1, 256);

//////////////////////////////////////////////////////////////////////////

// Measures a remove, dispatch, and re-add pair on one thread, as a self-rescheduled Work Contract does.
// The resident argument sets how many other joblets remain in the same 64-entry leaf:
//   * 0: every removal empties the leaf, so the next add updates the subtree mask again.
//   * 63: the leaf never empties, so the pair measures only the reservation and publish.
//
// The gap between 0 and 63 is the cost of an empty leaf and the upper bound on what a two-step
// removal could save; see docs/graveyard/two_step_removal.md. Reports time per pair, not per operation.
template<class tree_type>
static void bm_add_remove_pair_body(benchmark::State& state)
{
	const uint32_t num_resident = uint32_t(state.range(0));
	static constexpr joblet_priority_t k_priority = joblet_priority_t::normal;

	tree_type tree(1);

	basic_worker_team_t<tree_type> team(1, &tree);
	joblet_pool_t<compact_joblet_t> pool(1, num_resident + 1);
	bench_accumulator_t accumulator;

	// A fresh subtree allocates entries in index order, so the whole resident set sits in one leaf.
	team.run([&](uint32_t thread_index)
		{
			auto& context = team.context(thread_index);

			compact_joblet_t* joblets = pool.thread_slice(thread_index);

			for (uint32_t index = 0; index < num_resident + 1; ++index)
				tree.add(context, joblets[index], uint32_t(k_priority));
		});

	check_fast_path(state, team);

	bool underflowed = false;

	for (auto _ : state)
	{
		double seconds = 0.0;

		team.run([&](uint32_t thread_index)
			{
				auto& context = team.context(thread_index);

				const bench_clock_t::time_point start = bench_clock_t::now();

				for (uint32_t index = 0; index < k_batch_size; ++index)
				{
					// Re-add the removed joblet. The descent picks the lowest set bit, so a fixed joblet could still
					// be resident when num_resident > 0.
					joblet_t* joblet = tree.try_remove(context);
					if (joblet == nullptr) [[unlikely]]
					{
						underflowed = true;
						break;
					}

					// Dispatch inside the loop to match Work Contracts, where execute_next_contract invokes the task.
					to_bench_joblet<compact_joblet_t>(joblet)->dispatch();

					tree.add(context, *joblet, uint32_t(k_priority));
				}

				const bench_clock_t::time_point end = bench_clock_t::now();
				seconds = elapsed_seconds(start, end);
			});

		state.SetIterationTime(seconds);
		accumulator.add(seconds, k_batch_size);
	}

	if (underflowed)
		state.SkipWithError("Tree came up empty, the resident set did not stay in the tree");

	check_fast_path(state, team);
	drain_tree(state, team);

	accumulator.report(state);
}

static void bm_add_remove_pair(benchmark::State& state)
{
	bm_add_remove_pair_body<tree_t>(state);
}

BENCHMARK(bm_add_remove_pair)
	->UseManualTime()
	->ArgName("resident")
	->Arg(0)
	->Arg(63);

// Compares the three k_topology settings on the add/remove pair; see docs/benchmarks/topology.md.
BENCHMARK(bm_add_remove_pair_body<single_tree_t>)
	->Name("bm_topology_pair/topology:single_subtree")
	->UseManualTime()
	->ArgName("resident")
	->Arg(0)
	->Arg(63);

BENCHMARK(bm_add_remove_pair_body<tree_t>)
	->Name("bm_topology_pair/topology:single_domain")
	->UseManualTime()
	->ArgName("resident")
	->Arg(0)
	->Arg(63);

BENCHMARK(bm_add_remove_pair_body<multi_tree_t>)
	->Name("bm_topology_pair/topology:multi_domain")
	->UseManualTime()
	->ArgName("resident")
	->Arg(0)
	->Arg(63);

//////////////////////////////////////////////////////////////////////////

// Fixed batch size across all occupancy levels so every column averages the same operation count.
// Fits above the highest resident count without overflow; bench_full_tree.cpp measures full trees.
static constexpr uint32_t k_occupancy_batch = 256;

// Measures adds into a partially full subtree across occupancy levels between bm_add and full trees.
// Because an allocation does not mark a full leaf bit clear, high occupancy increases the chance
// that the free-entry scan visits full leaves and clears their bits.
//
// Only removals update the allocation hint, so a batch of adds leaves the hint behind after its
// first leaf and forces the scan path. The untimed removal after each batch takes whatever the
// descent finds, so free entries spread across the subtree as in steady state.
static void bm_add_occupancy(benchmark::State& state)
{
	const uint32_t num_resident = uint32_t(state.range(0));
	static constexpr joblet_priority_t k_priority = joblet_priority_t::normal;

	tree_t tree(1);

	worker_team_t team(1, &tree);
	joblet_pool_t<compact_joblet_t> pool(1, num_resident + k_occupancy_batch);
	bench_accumulator_t accumulator;

	// Joblets for the next timed batch; replaced after each iteration with the joblets that try_remove returns.
	std::vector<joblet_t*> batch(k_occupancy_batch);

	team.run([&](uint32_t thread_index)
		{
			thread_context_t& context = team.context(thread_index);

			compact_joblet_t* joblets = pool.thread_slice(thread_index);

			for (uint32_t index = 0; index < num_resident; ++index)
				tree.add(context, joblets[index], uint32_t(k_priority));

			for (uint32_t index = 0; index < k_occupancy_batch; ++index)
				batch[index] = &joblets[num_resident + index];
		});

	check_fast_path(state, team);

	bool underflowed = false;

	for (auto _ : state)
	{
		double seconds = 0.0;

		team.run([&](uint32_t thread_index)
			{
				thread_context_t& context = team.context(thread_index);

				const bench_clock_t::time_point start = bench_clock_t::now();

				for (uint32_t index = 0; index < k_occupancy_batch; ++index)
					tree.add(context, *batch[index], uint32_t(k_priority));

				const bench_clock_t::time_point end = bench_clock_t::now();
				seconds = elapsed_seconds(start, end);

				// Untimed: remove the batch count to restore the target occupancy for the next iteration.
				for (uint32_t index = 0; index < k_occupancy_batch; ++index)
				{
					joblet_t* joblet = tree.try_remove(context);
					if (joblet == nullptr) [[unlikely]]
					{
						underflowed = true;
						break;
					}

					batch[index] = joblet;
				}
			});

		state.SetIterationTime(seconds);
		accumulator.add(seconds, k_occupancy_batch);
	}

	if (underflowed)
		state.SkipWithError("Tree came up empty, the resident set did not stay in the tree");

	check_fast_path(state, team);
	drain_tree(state, team);

	accumulator.report(state);
}

BENCHMARK(bm_add_occupancy)
	->UseManualTime()
	->ArgName("resident")
	->Arg(0)
	->Arg(1024)
	->Arg(2048)
	->Arg(3072)
	->Arg(3584);

//////////////////////////////////////////////////////////////////////////

// Measures joblet_t::dispatch alone, without a tree, to separate dispatch overhead from tree cost.
// Each dispatch loads a function pointer from the joblet and makes one indirect call.
// Work Contracts instead indexes a separate std::function vector and makes a type-erased call.
static void bm_dispatch(benchmark::State& state)
{
	// No tree needed; this row measures only the caller's dispatch cost.
	worker_team_t team(1);
	joblet_pool_t<compact_joblet_t> pool(1, k_batch_size);
	bench_accumulator_t accumulator;

	for (auto _ : state)
	{
		double seconds = 0.0;

		team.run([&](uint32_t thread_index)
			{
				compact_joblet_t* joblets = pool.thread_slice(thread_index);

				const bench_clock_t::time_point start = bench_clock_t::now();

				for (uint32_t index = 0; index < k_batch_size; ++index)
					joblets[index].dispatch();

				const bench_clock_t::time_point end = bench_clock_t::now();
				seconds = elapsed_seconds(start, end);
			});

		state.SetIterationTime(seconds);
		accumulator.add(seconds, k_batch_size);
	}

	accumulator.report(state);
}

BENCHMARK(bm_dispatch)->UseManualTime();
