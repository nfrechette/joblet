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

#include "bench_graph_workload.h"
#include "bench_steal_policy.h"
#include "bench_utils.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <vector>

using namespace joblet;
using namespace joblet_bench;

// Measures fork-join tree traversals where each internal node spawns its children and later joins them.
// Uses a wall-clock watchdog instead of a miss budget because misses are normal on unbalanced trees
// while workers wait for children to spawn. fork_joblet_t and run_fork_join_traversal live in
// bench_graph_workload.h so the oneTBB arm runs the identical loop over the identical node type.
static constexpr std::chrono::seconds k_traversal_timeout{ 30 };

// All workers share one tree of k_fork_nodes_per_thread * num_threads nodes.
// A shared root preserves load imbalance across workers so steals balance uneven branches, while
// the per-thread node multiplier keeps work per thread constant as the team grows.

//////////////////////////////////////////////////////////////////////////

// Runs one fork-join benchmark across threads x shape x branching x weight x aliased x batched.
// Balanced and unbalanced shapes both have k_fork_nodes_per_thread * num_threads nodes.
// The unbalanced shape uses a UTS geometric spawn (depth cap 32) so workers with thin branches
// must steal mid-traversal.
//
// Each internal node runs twice (fork and join), so expected_dispatches is num_nodes + num_internal_nodes.
// ns_per_op divides by expected_dispatches so it compares directly with other rows.
// is_masked, is_timed, and steal_setup serve the steal rows; data_bytes > 0 serves bm_fork_join_steal_data.
template<bool is_masked = false, bool is_timed = false>
static void run_fork_join(benchmark::State& state, uint32_t num_threads, uint32_t shape_index, uint32_t branching, uint32_t weight,
	uint32_t is_aliased, uint32_t is_batched, const steal_setup_t* steal_setup = nullptr, uint32_t data_bytes = 0)
{
	const bool is_balanced = (shape_index == 0);

	// Named two-state axis (0 = one subtree per thread, 1 = one shared subtree) so report.py filters
	// can select either arm cleanly across thread counts.
	const uint32_t num_subtrees = (is_aliased != 0) ? 1 : num_threads;

	const fork_topology_t topology = build_fork_topology(is_balanced, branching, k_fork_nodes_per_thread * num_threads);

	// Assert the frontier bound only on aliased:0, which must stay on the fast path.
	// aliased:1 can overflow on purpose. Skip check_fast_path because the visit-count check guarantees
	// the tree is completely empty before stats could be read.
	if (is_aliased == 0 &&
		topology.max_live_nodes >= tree_t::k_num_joblets_per_subtree * num_subtrees)
	{
		state.SkipWithError("The frontier does not fit, this row would not be measuring the fast path");
		return;
	}

	tree_t tree(num_subtrees);

	worker_team_t team(num_threads, &tree);
	bench_accumulator_t accumulator;

	// One shared node array over the single shared tree.
	std::unique_ptr<fork_joblet_t[]> nodes(new fork_joblet_t[topology.num_nodes]);

	for (uint32_t index = 0; index < topology.num_nodes; ++index)
	{
		nodes[index].parent = topology.parent[index];
		nodes[index].first_child = topology.first_child[index];
		nodes[index].num_children = topology.num_children[index];
	}

	// Page-aligned data buffer split recursively among children in whole 64-byte cache lines.
	// Siblings never share a cache line; each parent writes its range before it publishes children.
	static constexpr uint32_t k_line_words = fork_joblet_t::k_range_data_words_per_line;
	const uint64_t data_lines = data_bytes / 64;
	std::unique_ptr<uint64_t[]> data_storage;
	uint64_t* data = nullptr;

	if (data_lines != 0)
	{
		static constexpr size_t k_page_words = 4096 / sizeof(uint64_t);

		data_storage.reset(new uint64_t[data_lines * k_line_words + k_page_words]);
		data = reinterpret_cast<uint64_t*>(align_to(reinterpret_cast<uintptr_t>(data_storage.get()), uintptr_t(4096)));

		// Compute each node's cache-line slice top-down from the root.
		std::vector<uint64_t> first_line(topology.num_nodes, 0);
		std::vector<uint64_t> num_lines(topology.num_nodes, 0);
		std::vector<uint32_t> pending{ 0 };
		num_lines[0] = data_lines;

		while (!pending.empty())
		{
			const uint32_t index = pending.back();
			pending.pop_back();

			const uint64_t count = topology.num_children[index];

			for (uint64_t child = 0; child < count; ++child)
			{
				const uint32_t child_index = topology.first_child[index] + uint32_t(child);
				const uint64_t begin = (num_lines[index] * child) / count;
				const uint64_t end = (num_lines[index] * (child + 1)) / count;

				first_line[child_index] = first_line[index] + begin;
				num_lines[child_index] = end - begin;
				pending.push_back(child_index);
			}
		}

		for (uint32_t index = 0; index < topology.num_nodes; ++index)
		{
			nodes[index].range_data = data + first_line[index] * k_line_words;
			nodes[index].range_words = uint32_t(num_lines[index] * k_line_words);
			nodes[index].dispatch_fun = &fork_joblet_t::dispatch_range_data;
		}

		// First-touch pages round-robin across workers so pages spread across NUMA nodes.
		// Traversals do not reset the buffer between rounds, as in a repeated frame loop.
		team.run([&](uint32_t thread_index)
			{
				const uint64_t lines_per_page = 4096 / 64;

				for (uint64_t page = thread_index; page * lines_per_page < data_lines; page += num_threads)
				{
					for (uint64_t line = page * lines_per_page; line < std::min(data_lines, (page + 1) * lines_per_page); ++line)
						data[line * k_line_words] = 0;
				}
			});
	}

	uint64_t num_internal_nodes = 0;
	for (uint32_t index = 0; index < topology.num_nodes; ++index)
	{
		if (topology.num_children[index] != 0)
			++num_internal_nodes;
	}

	const uint64_t expected_dispatches = topology.num_nodes + num_internal_nodes;

	std::atomic<bool> done{ false };
	std::atomic<bool> timed_out{ false };

	std::vector<uint64_t> ops_by_thread(num_threads, 0);

	// Per-thread publish histograms merged after the final iteration to avoid cache-line contention.
	// See publish_group_histogram_t in bench_graph_workload.h and docs/details/batch_add.md.
	std::vector<publish_group_histogram_t> publish_groups(num_threads);

	uint64_t previous_total_ops = 0;
	double best_traversal_seconds = std::numeric_limits<double>::max();

	for (auto _ : state)
	{
		done.store(false, std::memory_order_relaxed);
		timed_out.store(false, std::memory_order_relaxed);

		// Untimed: each worker resets a contiguous slice of nodes to fork phase with zero children left.
		team.run([&](uint32_t thread_index)
			{
				const uint32_t begin = (topology.num_nodes * thread_index) / num_threads;
				const uint32_t end = (topology.num_nodes * (thread_index + 1)) / num_threads;

				for (uint32_t index = begin; index < end; ++index)
				{
					nodes[index].phase = k_fork_phase;
					nodes[index].num_pending_children.store(0, std::memory_order_relaxed);
				}
			});

		// Omit check_fast_path here; see the frontier check above.

		const double seconds = team.run([&](uint32_t thread_index)
			{
				thread_context_t& context = team.context(thread_index);
				auto policy = make_steal_policy<is_masked, is_timed>(tree, context, steal_setup, thread_index);

				// Compute the watchdog inside the round after team.run updates team.deadline().
				const bench_clock_t::time_point watchdog = team.deadline() + k_traversal_timeout;

				// Publish the single root inside the timed window because submission is part of traversal time.
				if (thread_index == 0)
					policy.publish(nodes[0], joblet_priority_t::normal);

				// Instantiate batched and unbatched loops separately so the unbatched arm has no extra branch.
				if (is_batched != 0)
				{
					run_fork_join_traversal<true>(policy, nodes.get(), weight, done, timed_out,
						publish_groups[thread_index], watchdog, ops_by_thread[thread_index]);
				}
				else
				{
					run_fork_join_traversal(policy, nodes.get(), weight, done, timed_out,
						publish_groups[thread_index], watchdog, ops_by_thread[thread_index]);
				}
			});

		uint64_t total_ops = 0;
		for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
			total_ops += ops_by_thread[thread_index];

		if (total_ops - previous_total_ops != expected_dispatches)
		{
			state.SkipWithError("The traversal did not dispatch every node the expected number of times");
			break;
		}

		if (timed_out.load(std::memory_order_relaxed))
		{
			state.SkipWithError("The traversal did not finish before the watchdog");
			break;
		}

		state.SetIterationTime(seconds);
		accumulator.add(seconds, expected_dispatches);
		best_traversal_seconds = std::min(best_traversal_seconds, seconds);
		previous_total_ops = total_ops;
	}

	state.counters["traversal_us"] = best_traversal_seconds * 1.0e6;

	// Report topology_cv alongside thread_cv so readers can compare initial tree imbalance against final
	// work balance across threads. High topology_cv with low thread_cv shows that steals balanced the load.
	state.counters["topology_cv"] = topology.root_subtree_cv;
	state.counters["thread_cv"] = coefficient_of_variation(ops_by_thread.data(), num_threads);

	publish_group_histogram_t merged_groups;
	for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
		merged_groups.merge(publish_groups[thread_index]);

	merged_groups.report(state);

	drain_tree(state, team);
	report_barrier_parks(state, team);

	accumulator.report(state);
}

static void bm_fork_join(benchmark::State& state)
{
	run_fork_join(state, uint32_t(state.range(0)), uint32_t(state.range(1)), uint32_t(state.range(2)), uint32_t(state.range(3)),
		uint32_t(state.range(4)), uint32_t(state.range(5)));
}

static void register_fork_join_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	for (int64_t shape_index : { int64_t(0), int64_t(1) })
	{
		for (int64_t branching : { int64_t(2), int64_t(8) })
		{
			for (int64_t weight : { int64_t(0), int64_t(64) })
			{
				for (int64_t num_threads : { int64_t(1), max_threads / 2, max_threads })
				{
					if (num_threads < 1)
						continue;

					// aliased:0 gives one subtree per thread; aliased:1 puts all threads on one subtree.
					// Overflow on aliased:1 depends on branching; see bm_fork_join_population and docs/benchmarks/fork_join.md.
					// At 1 thread both states are identical, so register only aliased:0.
					const int64_t num_aliased_states = (num_threads == int64_t(1)) ? 1 : 2;

					for (int64_t is_aliased = 0; is_aliased < num_aliased_states; ++is_aliased)
					{
						// Compare batch add against single adds over the identical tree; read beside pub_per_group.
						for (int64_t is_batched = 0; is_batched < 2; ++is_batched)
							bench->Args({ num_threads, shape_index, branching, weight, is_aliased, is_batched });
					}
				}
			}
		}
	}

	bench->ArgNames({ "threads", "shape", "branching", "weight", "aliased", "batched" });
	bench->UseManualTime();
}

BENCHMARK(bm_fork_join)->Apply(register_fork_join_sweep);

// Measures bm_fork_join across the steal policies in bench_steal_policy.h (aliased:0, batched:0).
// All work starts in worker 0's subtree, so other workers must steal to participate, and unbalanced
// trees require mid-run steals. A steal mask of 0 leaves almost the whole tree to worker 0.
// Compare each tiered arm against every_subtree.
static void bm_fork_join_steal(benchmark::State& state)
{
	const uint32_t num_threads = uint32_t(state.range(0));
	const uint32_t shape_index = uint32_t(state.range(1));
	const uint32_t branching = uint32_t(state.range(2));
	const uint32_t weight = uint32_t(state.range(3));
	const steal_arm_t arm = steal_arm_t(uint32_t(state.range(4)));
	const uint64_t widen = uint64_t(state.range(5));

	if (arm == steal_arm_t::none)
	{
		run_fork_join(state, num_threads, shape_index, branching, weight, 0, 0);
		return;
	}

	steal_setup_t steal_setup;
	if (!build_steal_setup(state, arm, widen, num_threads, steal_setup))
		return;

	if (is_timed_steal_arm(arm))
		run_fork_join<true, true>(state, num_threads, shape_index, branching, weight, 0, 0, &steal_setup);
	else
		run_fork_join<true, false>(state, num_threads, shape_index, branching, weight, 0, 0, &steal_setup);
}

// Measures bm_fork_join_steal with jobs that own memory (branching 2, weight 0, aliased:0, batched:0).
// The root owns data_mb bytes; each child takes an equal slice of its parent's range and writes every
// cache line on its fork phase, as in quicksort. A stolen child pulls those lines from the parent's core.
// Sizes 2MB, 8MB, and 32MB match the Zen+ L3; data_mb 0 is the no-data control.
static void bm_fork_join_steal_data(benchmark::State& state)
{
	const uint32_t num_threads = uint32_t(state.range(0));
	const uint32_t shape_index = uint32_t(state.range(1));
	const uint32_t data_bytes = uint32_t(state.range(2)) * 1024 * 1024;
	const steal_arm_t arm = steal_arm_t(uint32_t(state.range(3)));
	const uint64_t widen = uint64_t(state.range(4));
	static constexpr uint32_t k_branching = 2;

	if (arm == steal_arm_t::none)
	{
		run_fork_join(state, num_threads, shape_index, k_branching, 0, 0, 0, nullptr, data_bytes);
		return;
	}

	steal_setup_t steal_setup;
	if (!build_steal_setup(state, arm, widen, num_threads, steal_setup))
		return;

	if (is_timed_steal_arm(arm))
		run_fork_join<true, true>(state, num_threads, shape_index, k_branching, 0, 0, 0, &steal_setup, data_bytes);
	else
		run_fork_join<true, false>(state, num_threads, shape_index, k_branching, 0, 0, 0, &steal_setup, data_bytes);
}

static void register_fork_join_steal_data_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	for (int64_t shape_index : { int64_t(0), int64_t(1) })
	{
		for (int64_t data_mb : { int64_t(0), int64_t(2), int64_t(8), int64_t(32) })
		{
			for (int64_t num_threads : { max_threads / 2, max_threads })
			{
				if (num_threads >= 2)
					register_steal_data_columns(bench, { num_threads, shape_index, data_mb }, true);
			}
		}
	}

	bench->ArgNames({ "threads", "shape", "data_mb", "steal", "widen" });
	bench->UseManualTime();
}

BENCHMARK(bm_fork_join_steal_data)->Apply(register_fork_join_steal_data_sweep);

static void register_fork_join_steal_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	for (int64_t shape_index : { int64_t(0), int64_t(1) })
	{
		for (int64_t branching : { int64_t(2), int64_t(8) })
		{
			for (int64_t weight : { int64_t(0), int64_t(64) })
			{
				for (int64_t num_threads : { max_threads / 2, max_threads })
				{
					if (num_threads < 2)
						continue;

					register_steal_columns(bench, { num_threads, shape_index, branching, weight }, true);
				}
			}
		}
	}

	bench->ArgNames({ "threads", "shape", "branching", "weight", "steal", "widen" });
	bench->UseManualTime();
}

BENCHMARK(bm_fork_join_steal)->Apply(register_fork_join_steal_sweep);

//////////////////////////////////////////////////////////////////////////

// Measures the live population formed by bm_fork_join across its aliased axis.
// fork_topology_t::max_live_nodes is a worst-case breadth-first upper bound; actual peaks are much lower.
// Ignore timed columns here because worker 0 calls get_stats() mid-run and perturbs cache lines.
// Runs only weight 0 and unbatched because neither changes the spawned population.
// See docs/benchmarks/fork_join.md.

// Sample every 256 removal attempts (not dispatches) so starved workers still sample on unbalanced trees.
static constexpr uint32_t k_population_sample_interval = 256;

static constexpr uint32_t k_population_weight = 0;

namespace
{
	// Population summary collected exclusively by worker 0.
	struct live_population_t
	{
		uint32_t max_live = 0;
		uint32_t max_spilled = 0;
		uint64_t sum_live = 0;
		uint64_t num_samples = 0;

		// Samples where total live joblets stayed below 64 * num_threads (one leaf per thread).
		// Below this threshold threads can stay inside their own leaf; above it, carry across leaves occurs.
		uint64_t num_samples_under_leaf = 0;

		void add(const tree_stats_t& stats, uint32_t num_threads)
		{
			const uint32_t num_live = stats.num_total_joblets;

			max_live = std::max(max_live, num_live);
			max_spilled = std::max(max_spilled, stats.num_spilled_joblets);

			sum_live += num_live;
			++num_samples;

			if (num_live < 64u * num_threads)
				++num_samples_under_leaf;
		}
	};

	// Wraps joblet_scheduler_t to sample tree stats periodically on the worker with a non-null population.
	struct sampling_scheduler_t
	{
		tree_t& tree;
		thread_context_t& context;
		live_population_t* population;
		uint32_t num_threads;
		uint32_t num_attempts = 0;

		joblet_t* try_acquire()
		{
			joblet_t* removed = tree.try_remove(context);

			if (population != nullptr && ++num_attempts >= k_population_sample_interval)
			{
				num_attempts = 0;
				population->add(tree.get_stats(), num_threads);
			}

			return removed;
		}

		void publish(joblet_t& joblet, joblet_priority_t priority) { tree.add(context, joblet, uint32_t(priority)); }

		void publish_batch(joblet_t* const* joblets, uint32_t count, joblet_priority_t priority)
		{
			tree.add(context, joblets, count, uint32_t(priority));
		}
	};
}

// Measures the live population across bm_fork_join's aliased sweep.
static void bm_fork_join_population(benchmark::State& state)
{
	const uint32_t num_threads = uint32_t(state.range(0));
	const uint32_t shape_index = uint32_t(state.range(1));
	const uint32_t branching = uint32_t(state.range(2));
	const uint32_t is_aliased = uint32_t(state.range(3));
	const bool is_balanced = (shape_index == 0);

	const uint32_t num_subtrees = (is_aliased != 0) ? 1 : num_threads;

	const fork_topology_t topology = build_fork_topology(is_balanced, branching, k_fork_nodes_per_thread * num_threads);

	// Omit the frontier assert here so this row can measure actual peak occupancy directly.

	tree_t tree(num_subtrees);

	worker_team_t team(num_threads, &tree);
	bench_accumulator_t accumulator;

	std::unique_ptr<fork_joblet_t[]> nodes(new fork_joblet_t[topology.num_nodes]);

	for (uint32_t index = 0; index < topology.num_nodes; ++index)
	{
		nodes[index].parent = topology.parent[index];
		nodes[index].first_child = topology.first_child[index];
		nodes[index].num_children = topology.num_children[index];
	}

	uint64_t num_internal_nodes = 0;
	for (uint32_t index = 0; index < topology.num_nodes; ++index)
	{
		if (topology.num_children[index] != 0)
			++num_internal_nodes;
	}

	const uint64_t expected_dispatches = topology.num_nodes + num_internal_nodes;

	std::atomic<bool> done{ false };
	std::atomic<bool> timed_out{ false };

	std::vector<uint64_t> ops_by_thread(num_threads, 0);
	std::vector<publish_group_histogram_t> publish_groups(num_threads);

	live_population_t population;
	uint64_t previous_total_ops = 0;

	for (auto _ : state)
	{
		done.store(false, std::memory_order_relaxed);
		timed_out.store(false, std::memory_order_relaxed);

		// Untimed: reset node phases and child counts before the traversal.
		team.run([&](uint32_t thread_index)
			{
				const uint32_t begin = (topology.num_nodes * thread_index) / num_threads;
				const uint32_t end = (topology.num_nodes * (thread_index + 1)) / num_threads;

				for (uint32_t index = begin; index < end; ++index)
				{
					nodes[index].phase = k_fork_phase;
					nodes[index].num_pending_children.store(0, std::memory_order_relaxed);
				}
			});

		const double seconds = team.run([&](uint32_t thread_index)
			{
				thread_context_t& context = team.context(thread_index);

				// Only worker 0 samples, from the first dispatch when it publishes the root.
				sampling_scheduler_t policy{ tree, context, thread_index == 0 ? &population : nullptr,
					num_threads, 0 };

				const bench_clock_t::time_point watchdog = team.deadline() + k_traversal_timeout;

				if (thread_index == 0)
					policy.publish(nodes[0], joblet_priority_t::normal);

				run_fork_join_traversal(policy, nodes.get(), k_population_weight, done, timed_out,
					publish_groups[thread_index], watchdog, ops_by_thread[thread_index]);
			});

		uint64_t total_ops = 0;
		for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
			total_ops += ops_by_thread[thread_index];

		// Verify all nodes ran so a stranded node cannot skew the population counters.
		if (total_ops - previous_total_ops != expected_dispatches)
		{
			state.SkipWithError("The traversal did not dispatch every node the expected number of times");
			break;
		}

		if (timed_out.load(std::memory_order_relaxed))
		{
			state.SkipWithError("The traversal did not finish before the watchdog");
			break;
		}

		state.SetIterationTime(seconds);
		accumulator.add(seconds, expected_dispatches);
		previous_total_ops = total_ops;
	}

	// Report the static frontier bound and tree capacity beside the measured population.
	state.counters["bound_live"] = double(topology.max_live_nodes);
	state.counters["capacity_entries"] = double(tree_t::k_num_joblets_per_subtree * num_subtrees);

	state.counters["max_live"] = double(population.max_live);
	state.counters["max_live_per_thread"] = double(population.max_live) / double(num_threads);
	state.counters["mean_live_per_thread"] = population.num_samples != 0
		? double(population.sum_live) / double(population.num_samples) / double(num_threads)
		: 0.0;
	state.counters["max_spilled"] = double(population.max_spilled);
	state.counters["under_leaf_pct"] = population.num_samples != 0
		? 100.0 * double(population.num_samples_under_leaf) / double(population.num_samples)
		: 0.0;
	state.counters["pop_samples"] = double(population.num_samples);

	drain_tree(state, team);
	report_barrier_parks(state, team);

	accumulator.report(state);
}

static void register_fork_join_population_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	for (int64_t shape_index : { int64_t(0), int64_t(1) })
	{
		for (int64_t branching : { int64_t(2), int64_t(8) })
		{
			for (int64_t num_threads : { int64_t(1), max_threads / 2, max_threads })
			{
				if (num_threads < 1)
					continue;

				// At 1 thread both states are identical, so register only aliased:0.
				const int64_t num_aliased_states = (num_threads == int64_t(1)) ? 1 : 2;

				for (int64_t is_aliased = 0; is_aliased < num_aliased_states; ++is_aliased)
					bench->Args({ num_threads, shape_index, branching, is_aliased });
			}
		}
	}

	bench->ArgNames({ "threads", "shape", "branching", "aliased" });
	bench->UseManualTime();

	// Three iterations suffice to stabilize peak population counts without long runtime.
	bench->Iterations(3);
}

BENCHMARK(bm_fork_join_population)->Apply(register_fork_join_population_sweep);
