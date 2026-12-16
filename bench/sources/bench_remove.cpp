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
static constexpr int64_t k_first_priority = 0;
static constexpr int64_t k_last_priority = int64_t(k_num_priorities) - 1;

//////////////////////////////////////////////////////////////////////////

// Measures uncontended removals from the worker's own subtree, filled outside the clock.
// try_remove_from_subtree unrolls all four priorities: realtime exits on the first branch, while
// low falls through all four. A sweep over priority measures the cost of that unrolled cascade
// across the four aliased masks on one cache line.
template<class tree_type>
static void bm_remove_hit_body(benchmark::State& state)
{
	const joblet_priority_t priority = joblet_priority_t(uint32_t(state.range(0)));

	tree_type tree(1);

	basic_worker_team_t<tree_type> team(1, &tree);
	joblet_pool_t<compact_joblet_t> pool(1, k_batch_size);
	bench_accumulator_t accumulator;

	for (auto _ : state)
	{
		// Fill outside the timed window.
		team.run([&](uint32_t thread_index)
			{
				auto& context = team.context(thread_index);

				compact_joblet_t* joblets = pool.thread_slice(thread_index);

				for (uint32_t index = 0; index < k_batch_size; ++index)
					tree.add(context, joblets[index], uint32_t(priority));
			});

		check_fast_path(state, team);

		double seconds = 0.0;
		uint64_t num_removed = 0;

		team.run([&](uint32_t thread_index)
			{
				auto& context = team.context(thread_index);

				const bench_clock_t::time_point start = bench_clock_t::now();

				uint64_t count = 0;
				while (tree.try_remove(context) != nullptr)
					++count;

				const bench_clock_t::time_point end = bench_clock_t::now();
				seconds = elapsed_seconds(start, end);
				num_removed = count;
			});

		// The final empty try_remove sits inside the timed window; one miss in k_batch_size hits is negligible.
		state.SetIterationTime(seconds);
		accumulator.add(seconds, num_removed);

		drain_tree(state, team);
	}

	accumulator.report(state);
}

static void bm_remove_hit(benchmark::State& state)
{
	bm_remove_hit_body<tree_t>(state);
}

BENCHMARK(bm_remove_hit)
	->UseManualTime()
	->ArgName("priority")
	->DenseRange(k_first_priority, k_last_priority);

// Compares the three k_topology settings on local removals; see docs/benchmarks/topology.md.
BENCHMARK(bm_remove_hit_body<single_tree_t>)
	->Name("bm_topology_remove_hit/topology:single_subtree")
	->UseManualTime()
	->ArgName("priority")
	->DenseRange(k_first_priority, k_last_priority);

BENCHMARK(bm_remove_hit_body<tree_t>)
	->Name("bm_topology_remove_hit/topology:single_domain")
	->UseManualTime()
	->ArgName("priority")
	->DenseRange(k_first_priority, k_last_priority);

BENCHMARK(bm_remove_hit_body<multi_tree_t>)
	->Name("bm_topology_remove_hit/topology:multi_domain")
	->UseManualTime()
	->ArgName("priority")
	->DenseRange(k_first_priority, k_last_priority);

//////////////////////////////////////////////////////////////////////////

// Measures try_remove on an empty tree, which is the steady state of an idle worker poll loop.
// The call scans the local subtree, scans the root, checks the spill gate, and returns nullptr
// without any reservation or dirty cache lines.
template<class tree_type>
static void bm_remove_miss_body(benchmark::State& state)
{
	tree_type tree(1);

	basic_worker_team_t<tree_type> team(1, &tree);
	bench_accumulator_t accumulator;

	for (auto _ : state)
	{
		double seconds = 0.0;

		team.run([&](uint32_t thread_index)
			{
				auto& context = team.context(thread_index);

				const bench_clock_t::time_point start = bench_clock_t::now();

				for (uint32_t index = 0; index < k_batch_size; ++index)
					benchmark::DoNotOptimize(tree.try_remove(context));

				const bench_clock_t::time_point end = bench_clock_t::now();
				seconds = elapsed_seconds(start, end);
			});

		state.SetIterationTime(seconds);
		accumulator.add(seconds, k_batch_size);
	}

	accumulator.report(state);
}

static void bm_remove_miss(benchmark::State& state)
{
	bm_remove_miss_body<tree_t>(state);
}

BENCHMARK(bm_remove_miss)->UseManualTime();

// Compares the three k_topology settings on empty-tree misses; see docs/benchmarks/topology.md.
// single_subtree skips the root scan and checks only the four subtree masks and spill counts.
BENCHMARK(bm_remove_miss_body<single_tree_t>)->Name("bm_topology_remove_miss/topology:single_subtree")->UseManualTime();
BENCHMARK(bm_remove_miss_body<tree_t>)->Name("bm_topology_remove_miss/topology:single_domain")->UseManualTime();
BENCHMARK(bm_remove_miss_body<multi_tree_t>)->Name("bm_topology_remove_miss/topology:multi_domain")->UseManualTime();

//////////////////////////////////////////////////////////////////////////

// Measures the priority-mask overload of try_remove against the default walk on hits and misses.
// The masked overload runs its own loop; see [Priority Mask] in joblet_tree.impl.h.
//   * mask:0 (none): default try_remove(context) as the control.
//   * mask:1 (all): masked try_remove with all priorities enabled.
//   * mask:2 (one): masked try_remove with only the active priority (or low on the miss row).
//   * mask:3 (held): masked try_remove with steal mask 0 while work sits in another subtree.
enum class remove_mask_arm_t : uint32_t
{
	none = 0,
	all = 1,
	one = 2,
	held = 3,
};

// Drains the tree until try_remove returns nullptr.
// arm is a template parameter so each arm runs a direct loop with no runtime branch.
template<remove_mask_arm_t arm>
static uint64_t remove_until_empty(tree_t& tree, thread_context_t& context, uint32_t priority)
{
	uint64_t count = 0;

	if constexpr (arm == remove_mask_arm_t::none)
	{
		(void)priority;
		while (tree.try_remove(context) != nullptr)
			++count;
	}
	else if constexpr (arm == remove_mask_arm_t::all)
	{
		(void)priority;
		while (tree.try_remove(context, tree_t::k_all_priorities_mask) != nullptr)
			++count;
	}
	else
	{
		const uint32_t priority_mask = 1U << priority;
		while (tree.try_remove(context, priority_mask) != nullptr)
			++count;
	}

	return count;
}

template<remove_mask_arm_t arm>
static void remove_misses(tree_t& tree, thread_context_t& context)
{
	for (uint32_t index = 0; index < k_batch_size; ++index)
	{
		if constexpr (arm == remove_mask_arm_t::none)
			benchmark::DoNotOptimize(tree.try_remove(context));
		else if constexpr (arm == remove_mask_arm_t::all)
			benchmark::DoNotOptimize(tree.try_remove(context, tree_t::k_all_priorities_mask));
		else if constexpr (arm == remove_mask_arm_t::one)
			benchmark::DoNotOptimize(tree.try_remove(context, 1U << uint32_t(joblet_priority_t::low)));
		else
		{
			// Hide the zero steal mask from the optimizer so it cannot fold the root-mask test.
			uint64_t steal_mask = 0;
			benchmark::DoNotOptimize(steal_mask);
			benchmark::DoNotOptimize(tree.try_remove(context, tree_t::k_all_priorities_mask, steal_mask));
		}
	}
}

static void bm_remove_hit_masked(benchmark::State& state)
{
	const uint32_t priority = uint32_t(state.range(0));
	const remove_mask_arm_t arm = remove_mask_arm_t(uint32_t(state.range(1)));

	tree_t tree(1);

	worker_team_t team(1, &tree);
	joblet_pool_t<compact_joblet_t> pool(1, k_batch_size);
	bench_accumulator_t accumulator;

	for (auto _ : state)
	{
		// Fill outside the timed window.
		team.run([&](uint32_t thread_index)
			{
				thread_context_t& context = team.context(thread_index);

				compact_joblet_t* joblets = pool.thread_slice(thread_index);

				for (uint32_t index = 0; index < k_batch_size; ++index)
					tree.add(context, joblets[index], priority);
			});

		check_fast_path(state, team);

		double seconds = 0.0;
		uint64_t num_removed = 0;

		team.run([&](uint32_t thread_index)
			{
				thread_context_t& context = team.context(thread_index);

				const bench_clock_t::time_point start = bench_clock_t::now();

				uint64_t count = 0;
				if (arm == remove_mask_arm_t::none)
					count = remove_until_empty<remove_mask_arm_t::none>(tree, context, priority);
				else if (arm == remove_mask_arm_t::all)
					count = remove_until_empty<remove_mask_arm_t::all>(tree, context, priority);
				else
					count = remove_until_empty<remove_mask_arm_t::one>(tree, context, priority);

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

BENCHMARK(bm_remove_hit_masked)
	->UseManualTime()
	->ArgNames({ "priority", "mask" })
	->ArgsProduct({ benchmark::CreateDenseRange(k_first_priority, k_last_priority, 1), { 0, 1, 2 } });

static void bm_remove_miss_masked(benchmark::State& state)
{
	const remove_mask_arm_t arm = remove_mask_arm_t(uint32_t(state.range(0)));

	// The held arm places one joblet in a second subtree outside the steal mask to measure a tiered
	// policy miss while work exists elsewhere.
	const bool is_held = arm == remove_mask_arm_t::held;
	tree_t tree(is_held ? 2 : 1);

	worker_team_t team(1, &tree);
	bench_accumulator_t accumulator;

	compact_joblet_t outside_joblet;
	thread_context_t outside_context;

	if (is_held)
	{
		outside_context.initialize(tree, 1);
		tree.add(outside_context, outside_joblet, uint32_t(joblet_priority_t::low));
	}

	for (auto _ : state)
	{
		double seconds = 0.0;

		team.run([&](uint32_t thread_index)
			{
				thread_context_t& context = team.context(thread_index);

				const bench_clock_t::time_point start = bench_clock_t::now();

				if (arm == remove_mask_arm_t::none)
					remove_misses<remove_mask_arm_t::none>(tree, context);
				else if (arm == remove_mask_arm_t::all)
					remove_misses<remove_mask_arm_t::all>(tree, context);
				else if (arm == remove_mask_arm_t::one)
					remove_misses<remove_mask_arm_t::one>(tree, context);
				else
					remove_misses<remove_mask_arm_t::held>(tree, context);

				const bench_clock_t::time_point end = bench_clock_t::now();
				seconds = elapsed_seconds(start, end);
			});

		state.SetIterationTime(seconds);
		accumulator.add(seconds, k_batch_size);
	}

	// Default try_remove in drain_tree reaches the second subtree through the root scan.
	if (is_held)
		drain_tree(state, team);

	accumulator.report(state);
}

BENCHMARK(bm_remove_miss_masked)
	->UseManualTime()
	->ArgName("mask")
	->DenseRange(0, 3);

//////////////////////////////////////////////////////////////////////////

// Measures cross-subtree steals with two threads and two subtrees.
// The producer fills its subtree outside the clock; the consumer drains it inside the clock.
// Because the consumer's own subtree is empty, every call falls through to the root scan and
// pulls the producer's leaf line across cores. layout is non-null only for bm_domain_steal.
template<class tree_type>
static void run_remove_steal(benchmark::State& state, const domain_layout_t* layout)
{
	static constexpr uint32_t k_producer_thread = 0;
	static constexpr uint32_t k_consumer_thread = 1;

	tree_type tree = make_bench_tree<tree_type>(2, layout);

	basic_worker_team_t<tree_type> team(2, &tree);
	joblet_pool_t<bench_joblet_t> pool(2, k_batch_size);
	bench_accumulator_t accumulator;
	apply_domain_layout(team, tree, layout);

	for (auto _ : state)
	{
		team.run([&](uint32_t thread_index)
			{
				auto& context = team.context(thread_index);

				if (thread_index != k_producer_thread)
					return;

				bench_joblet_t* joblets = pool.thread_slice(thread_index);

				for (uint32_t index = 0; index < k_batch_size; ++index)
					tree.add(context, joblets[index], uint32_t(joblet_priority_t::normal));
			});

		check_fast_path(state, team);

		double seconds = 0.0;
		uint64_t num_removed = 0;

		team.run([&](uint32_t thread_index)
			{
				auto& context = team.context(thread_index);

				if (thread_index != k_consumer_thread)
					return;

				const bench_clock_t::time_point start = bench_clock_t::now();

				uint64_t count = 0;
				while (tree.try_remove(context) != nullptr)
					++count;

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

static void bm_remove_steal(benchmark::State& state)
{
	run_remove_steal<tree_t>(state, nullptr);
}

BENCHMARK(bm_remove_steal)->UseManualTime();

// Compares bm_remove_steal across domain topologies on two threads on one CCX so only the scan changes:
//   * single_domain: tree_t, identical to bm_remove_steal.
//   * multi_one_domain: both subtrees in one domain; the scan reads the top mask and one domain mask.
//   * multi_per_thread: one domain per subtree; the scan reads two masks and a drain clears two levels.
// See docs/benchmarks/topology.md.
template<class tree_type, domain_layout_kind_t layout_kind>
static void bm_domain_steal(benchmark::State& state)
{
	const domain_layout_t layout = make_domain_layout(2, layout_kind);
	const bool is_multi = joblet::joblet_impl::k_is_multi_domain<typename tree_type::settings_type>;

	run_remove_steal<tree_type>(state, is_multi ? &layout : nullptr);
}

BENCHMARK(bm_domain_steal<tree_t, domain_layout_kind_t::one_domain>)
	->Name("bm_domain_steal/topology:single_domain")
	->UseManualTime();

BENCHMARK(bm_domain_steal<multi_tree_t, domain_layout_kind_t::one_domain>)
	->Name("bm_domain_steal/topology:multi_one_domain")
	->UseManualTime();

BENCHMARK(bm_domain_steal<multi_tree_t, domain_layout_kind_t::per_thread>)
	->Name("bm_domain_steal/topology:multi_per_thread")
	->UseManualTime();
