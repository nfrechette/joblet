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

// Measures cold paths that run only after a subtree or tree fills completely.
// Compare these rows against bm_add in bench_add.cpp to see the cost of overflow.
// These rows omit check_fast_path because they overflow on purpose.

// Cold operations per timed batch; smaller than a 4096-entry subtree because setup refills the tree each round.
static constexpr uint32_t k_cold_batch_size = 1024;

// Shorter minimum time because tree setup takes much longer than the timed batch.
static constexpr double k_cold_min_time = 0.1;

// Payload weights for bm_drain_full_subtree: 0 is pure scheduler, 64 is ~94ns, 256 is ~496ns (docs/benchmark.md).
// Multiple weights show what fraction of a full-subtree drain the tree itself costs.
static constexpr int64_t k_weights[] = { 0, 64, 256 };

namespace
{
	// Fills the context's own subtree completely.
	// Templated on joblet_type_t so single-thread rows use compact_joblet_t and contended rows use bench_joblet_t.
	template<typename joblet_type_t>
	void fill_own_subtree(tree_t& tree, thread_context_t& context, joblet_type_t* joblets, joblet_priority_t priority)
	{
		for (uint32_t index = 0; index < k_num_joblets_per_subtree; ++index)
			tree.add(context, joblets[index], uint32_t(priority));
	}
}

//////////////////////////////////////////////////////////////////////////

// Measures adds when the worker's own subtree is full but a second subtree has free entries.
// Exercises try_borrow_free_entry, which sits out of line so the common add path stays compact.
static void bm_add_borrow(benchmark::State& state)
{
	tree_t tree(2);

	worker_team_t team(1, &tree);
	joblet_pool_t<compact_joblet_t> pool(1, k_num_joblets_per_subtree + k_cold_batch_size);
	bench_accumulator_t accumulator;

	for (auto _ : state)
	{
		double seconds = 0.0;

		team.run([&](uint32_t thread_index)
			{
				thread_context_t& context = team.context(thread_index);

				compact_joblet_t* joblets = pool.thread_slice(0);

				fill_own_subtree(tree, context, joblets, joblet_priority_t::normal);

				// The worker's own subtree is full, so each add borrows from the second subtree.
				const bench_clock_t::time_point start = bench_clock_t::now();

				for (uint32_t index = 0; index < k_cold_batch_size; ++index)
					tree.add(context, joblets[k_num_joblets_per_subtree + index], uint32_t(joblet_priority_t::normal));

				const bench_clock_t::time_point end = bench_clock_t::now();
				seconds = elapsed_seconds(start, end);
			});

		state.SetIterationTime(seconds);
		accumulator.add(seconds, k_cold_batch_size);

		drain_tree(state, team);
	}

	accumulator.report(state);
}

BENCHMARK(bm_add_borrow)->UseManualTime()->MinTime(k_cold_min_time);

//////////////////////////////////////////////////////////////////////////

// Measures adds into a full tree that holds lower-priority work.
// Each add scans for a lower-priority joblet, spills it, and publishes the higher-priority joblet in its slot.
static void bm_add_evict(benchmark::State& state)
{
	tree_t tree(1);

	worker_team_t team(1, &tree);
	joblet_pool_t<compact_joblet_t> pool(1, k_num_joblets_per_subtree + k_cold_batch_size);
	bench_accumulator_t accumulator;

	for (auto _ : state)
	{
		double seconds = 0.0;

		team.run([&](uint32_t thread_index)
			{
				thread_context_t& context = team.context(thread_index);

				compact_joblet_t* joblets = pool.thread_slice(0);

				// Fill at low priority so every realtime add displaces a resident joblet.
				fill_own_subtree(tree, context, joblets, joblet_priority_t::low);

				const bench_clock_t::time_point start = bench_clock_t::now();

				for (uint32_t index = 0; index < k_cold_batch_size; ++index)
					tree.add(context, joblets[k_num_joblets_per_subtree + index], uint32_t(joblet_priority_t::realtime));

				const bench_clock_t::time_point end = bench_clock_t::now();
				seconds = elapsed_seconds(start, end);
			});

		state.SetIterationTime(seconds);
		accumulator.add(seconds, k_cold_batch_size);

		drain_tree(state, team);
	}

	accumulator.report(state);
}

BENCHMARK(bm_add_evict)->UseManualTime()->MinTime(k_cold_min_time);

//////////////////////////////////////////////////////////////////////////

// Measures adds into a full tree where all resident work has higher priority.
// Fills at realtime and adds at normal so each add runs the failed eviction scan at low before it spills.
// An add at low priority would skip the eviction loop.
static void bm_add_spill(benchmark::State& state)
{
	tree_t tree(1);

	worker_team_t team(1, &tree);
	joblet_pool_t<compact_joblet_t> pool(1, k_num_joblets_per_subtree + k_cold_batch_size);
	bench_accumulator_t accumulator;

	for (auto _ : state)
	{
		double seconds = 0.0;

		team.run([&](uint32_t thread_index)
			{
				thread_context_t& context = team.context(thread_index);

				compact_joblet_t* joblets = pool.thread_slice(0);

				fill_own_subtree(tree, context, joblets, joblet_priority_t::realtime);

				const bench_clock_t::time_point start = bench_clock_t::now();

				for (uint32_t index = 0; index < k_cold_batch_size; ++index)
					tree.add(context, joblets[k_num_joblets_per_subtree + index], uint32_t(joblet_priority_t::normal));

				const bench_clock_t::time_point end = bench_clock_t::now();
				seconds = elapsed_seconds(start, end);
			});

		state.SetIterationTime(seconds);
		accumulator.add(seconds, k_cold_batch_size);

		drain_tree(state, team);
	}

	accumulator.report(state);
}

BENCHMARK(bm_add_spill)->UseManualTime()->MinTime(k_cold_min_time);

//////////////////////////////////////////////////////////////////////////

// Measures multi-threaded overflow across two arms:
//   * evict: each worker's own subtree is full of lower-priority work it can displace.
//   * spill: each worker's own subtree holds only higher-priority work, while unowned subtrees hold
//     lower-priority work. A tree-wide rule displaces from unowned subtrees; a local rule spills.
//
// Read ns_per_op rather than best_ns_per_op on this row. Cross-subtree eviction empties subtrees
// mid-batch, so threads either converge on one victim or scatter by race. The minimum selects the
// rare scattered round rather than typical behavior.
static void bm_add_evict_contended(benchmark::State& state)
{
	const uint32_t num_threads = uint32_t(state.range(0));
	const contended_overflow_layout_t layout = make_contended_overflow_layout(num_threads, evict_outcome_t(state.range(1)));
	const uint32_t num_unowned_subtrees = layout.num_unowned_subtrees;
	const uint32_t num_subtrees = num_threads + num_unowned_subtrees;

	if (num_subtrees > tree_t::k_max_subtrees)
	{
		// A 64-bit root mask caps the tree at k_max_subtrees; skip cleanly on wider machines.
		state.SkipWithError("More subtrees than the root mask holds");
		return;
	}

	tree_t tree(num_subtrees);

	worker_team_t team(num_threads, &tree);

	// Use cache-line-padded joblets because any thread can drain a displaced joblet from a spill list.
	joblet_pool_t<bench_joblet_t> pool(num_subtrees, k_num_joblets_per_subtree + k_contended_batch_size);
	bench_accumulator_t accumulator;

	// Bind unowned contexts by explicit index to the subtrees past the worker team.
	// worker_team_t binds by index and does not advance the tree's registration counter, so an
	// unindexed initialize(tree) call would overlap worker 0 and break the spill arm.
	std::vector<thread_context_t> unowned_contexts(num_unowned_subtrees);
	for (uint32_t index = 0; index < num_unowned_subtrees; ++index)
	{
		if (!unowned_contexts[index].initialize(tree, num_threads + index))
		{
			state.SkipWithError("Could not seat the unowned subtrees");
			return;
		}
	}

	for (auto _ : state)
	{
		// Flush cached free entries back to the tree masks before refill so the tree is completely full
		// when the timed adds begin.
		for (uint32_t index = 0; index < num_unowned_subtrees; ++index)
		{
			unowned_contexts[index].flush();
			fill_own_subtree(tree, unowned_contexts[index], pool.thread_slice(num_threads + index), joblet_priority_t::low);
		}

		// Fill in a separate round so no early worker borrows from a subtree that is not full yet.
		// Each worker flushes its own context here before it fills its subtree.
		team.run([&](uint32_t thread_index)
			{
				team.context(thread_index).flush();
				fill_own_subtree(tree, team.context(thread_index), pool.thread_slice(thread_index), layout.resident_priority);
			});

		// Use team.run's wall time so wake-up skew stays inside the measured window.
		const double seconds = team.run([&](uint32_t thread_index)
			{
				thread_context_t& context = team.context(thread_index);
				bench_joblet_t* joblets = pool.thread_slice(thread_index) + k_num_joblets_per_subtree;

				for (uint32_t index = 0; index < k_contended_batch_size; ++index)
					tree.add(context, joblets[index], uint32_t(layout.added_priority));
			});

		// Every overflow add puts exactly one joblet on a spill list (either the victim or the newcomer).
		// A lower count means an add found a free slot instead of overflow.
		const uint32_t num_expected_spills = num_threads * k_contended_batch_size;

		// Read stats from the last worker out; see basic_worker_team_t::last_round_stats.
		const tree_stats_t stats = team.last_round_stats();

		if (stats.num_spilled_joblets != num_expected_spills || stats.num_free_entries != 0)
		{
			state.SkipWithError("The tree was not full for every add");
			break;
		}

		state.SetIterationTime(seconds);
		accumulator.add(seconds, num_expected_spills);

		drain_tree(state, team);
	}

	report_barrier_parks(state, team);
	accumulator.report(state);
}

// Sweep and layout live in bench_utils.h, shared with bm_counters_add_overflow.
BENCHMARK(bm_add_evict_contended)->Apply(register_contended_sweep);

//////////////////////////////////////////////////////////////////////////

// Measures removals while spilled joblets wait on a spill list.
// Each removal hands its freed slot straight to a spilled joblet and publishes it into the tree.
// Compare against bm_remove_hit to see the cost of the spill-drain path.
static void bm_remove_drains_spill(benchmark::State& state)
{
	tree_t tree(1);

	worker_team_t team(1, &tree);
	joblet_pool_t<compact_joblet_t> pool(1, k_num_joblets_per_subtree + k_cold_batch_size);
	bench_accumulator_t accumulator;

	for (auto _ : state)
	{
		double seconds = 0.0;
		uint64_t num_removed = 0;

		team.run([&](uint32_t thread_index)
			{
				thread_context_t& context = team.context(thread_index);

				compact_joblet_t* joblets = pool.thread_slice(0);

				// Fill the tree and overflow it to populate the spill list.
				fill_own_subtree(tree, context, joblets, joblet_priority_t::realtime);

				for (uint32_t index = 0; index < k_cold_batch_size; ++index)
					tree.add(context, joblets[k_num_joblets_per_subtree + index], uint32_t(joblet_priority_t::normal));

				const bench_clock_t::time_point start = bench_clock_t::now();

				uint64_t count = 0;
				for (uint32_t index = 0; index < k_cold_batch_size; ++index)
				{
					if (tree.try_remove(context) != nullptr)
						++count;
				}

				const bench_clock_t::time_point end = bench_clock_t::now();
				seconds = elapsed_seconds(start, end);
				num_removed = count;
			});

		state.SetIterationTime(seconds);
		accumulator.add(seconds, num_removed);

		drain_tree(state, team);
	}

	accumulator.report(state);
}

BENCHMARK(bm_remove_drains_spill)->UseManualTime()->MinTime(k_cold_min_time);

//////////////////////////////////////////////////////////////////////////

// Measures one thread as it drains a full 4096-entry subtree across three payload weights.
// Because every leaf is full, every release finds free_joblet_mask empty and updates free_leaf_mask.
//
// At weight 0, drain_us is pure tree and dispatch time for a full subtree.
// At weights 64 and 256, drain_us shows the total wall time of a full subtree backlog.
// Read drain_us rather than per-item time.
static void bm_drain_full_subtree(benchmark::State& state)
{
	const uint32_t weight = uint32_t(state.range(0));

	tree_t tree(1);

	worker_team_t team(1, &tree);
	joblet_pool_t<compact_joblet_t> pool(1, k_num_joblets_per_subtree);
	bench_accumulator_t accumulator;

	// Track the fastest round because every round runs the identical single-threaded workload.
	double best_drain_seconds = std::numeric_limits<double>::max();

	for (auto _ : state)
	{
		double seconds = 0.0;
		uint64_t num_removed = 0;

		// Fill outside the timed window so the clock covers only descent, dispatch, and release.
		team.run([&](uint32_t thread_index)
			{
				thread_context_t& context = team.context(thread_index);

				compact_joblet_t* joblets = pool.thread_slice(0);

				fill_own_subtree(tree, context, joblets, joblet_priority_t::normal);
			});

		// Exactly 4096 entries still fit on the fast path without overflow.
		check_fast_path(state, team);

		team.run([&](uint32_t thread_index)
			{
				thread_context_t& context = team.context(thread_index);

				const bench_clock_t::time_point start = bench_clock_t::now();

				uint64_t count = 0;
				while (joblet_t* joblet = tree.try_remove(context))
				{
					// Include dispatch inside the clock so the drain reflects real caller work.
					to_bench_joblet<compact_joblet_t>(joblet)->dispatch();

					spin(weight);

					++count;
				}

				const bench_clock_t::time_point end = bench_clock_t::now();
				seconds = elapsed_seconds(start, end);
				num_removed = count;
			});

		if (num_removed != k_num_joblets_per_subtree) [[unlikely]]
		{
			// With one thread and no concurrent adds, one pass must drain all 4096 entries.
			state.SkipWithError("The subtree did not drain in one pass");
			break;
		}

		// The final empty try_remove sits inside the timed window as part of the empty check.
		state.SetIterationTime(seconds);
		accumulator.add(seconds, num_removed);
		best_drain_seconds = std::min(best_drain_seconds, seconds);
	}

	state.counters["drain_us"] = best_drain_seconds * 1.0e6;

	accumulator.report(state);
}

static void register_weight_sweep(benchmark::internal::Benchmark* bench)
{
	for (int64_t weight : k_weights)
		bench->Arg(weight);

	bench->ArgName("weight");
	bench->UseManualTime();
	bench->MinTime(k_cold_min_time);
}

BENCHMARK(bm_drain_full_subtree)->Apply(register_weight_sweep);
