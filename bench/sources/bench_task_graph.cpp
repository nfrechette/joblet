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

#include <atomic>
#include <chrono>
#include <memory>
#include <vector>

using namespace joblet;
using namespace joblet_bench;

// Task graph benchmarks where each dispatch publishes its ready dependents, so the live tree
// population grows and shrinks during the traversal.
//
// A wall-clock watchdog replaces bench_utils.h's starvation budget here. Empty try_acquire() calls
// are normal between DAG layers and on single-node chains, whereas a traversal that hangs must exit.
//
// The shared node types and policy-templated drain loops live in bench_graph_workload.h so
// bench_tbb_graph.cpp executes the exact same traversal code.
static constexpr std::chrono::seconds k_traversal_timeout{ 30 };

// Chain length for bm_task_graph_chain. See docs/benchmarks/latency.md.
static constexpr uint32_t k_chain_length = 2048;

//////////////////////////////////////////////////////////////////////////
// Shared write probe
//
// Calibration row that measures the per-node ns cost of a Shared-to-Exclusive upgrade on a line
// that all workers also read (the root mask access pattern). Sweeps 0, 1, 2, and 4 writes per
// dispatch so the slope gives the cost per contended write.
//
// On Zen+, AMD uProf ChangeToX counts showed joblet performs fewer upgrades than a per-thread
// queue on stencil (1.223 vs 2.401 per node), while this sweep puts one contended write at +678
// cycles (+683 retire-queue stall cycles). See docs/benchmarks/task_graph.md.
//
// Needs no hardware counters or root, so it lives here instead of bench_counters.cpp.

// Contended cache line for the write probe. Placed on its own cache line at file scope so dispatch
// thunks reach it without a per-node pointer.
alignas(k_false_sharing_size) static std::atomic<uint64_t> g_shared_write_probe{ 0 };

// Replaces dag_joblet_t's empty thunk for bm_task_graph_write_probe. Reads the line once even when
// num_writes is zero so the line stays shared in every core. Read only the slope across write
// counts, not the zero-write baseline.
template<uint32_t num_writes>
static void probe_dispatch(dag_joblet_t*)
{
	benchmark::DoNotOptimize(g_shared_write_probe.load(std::memory_order_relaxed));

	// Release order matches publish_work_masks on the root mask. A read-modify-write requires
	// exclusive line ownership even when the bit value does not change.
	for (uint32_t index = 0; index < num_writes; ++index)
		g_shared_write_probe.fetch_or(1, std::memory_order_release);
}

static dag_joblet_t::dispatch_t probe_dispatch_for(uint32_t num_writes)
{
	switch (num_writes)
	{
	case 0: return &probe_dispatch<0>;
	case 1: return &probe_dispatch<1>;
	case 2: return &probe_dispatch<2>;
	default: return &probe_dispatch<4>;
	}
}

//////////////////////////////////////////////////////////////////////////

// Runs a task graph traversal over threads x shape x weight x batched.
// See docs/benchmarks/task_graph.md for the four DAG shapes.
//
// Optional parameters support specialized rows: has_payload (payload rows), alias_group
// (bm_task_graph_alias), is_masked/is_timed/steal_setup (bm_task_graph_steal*), column_bytes
// (bm_task_graph_steal_data), and tree_type/layout (bm_domain_graph).
template<bool has_payload = false, bool is_masked = false, bool is_timed = false, class tree_type = tree_t>
static void run_task_graph(benchmark::State& state, uint32_t num_threads, uint32_t shape_index, uint32_t weight, uint32_t is_batched, uint32_t alias_group = 1,
	const steal_setup_t* steal_setup = nullptr, uint32_t column_bytes = 0, const domain_layout_t* layout = nullptr)
{
	const uint32_t num_subtrees = num_threads / alias_group;

	const dag_shape_t& shape = k_dag_shapes[shape_index];

	const dag_topology_t topology = build_dag_topology(shape);

	tree_type tree = make_bench_tree<tree_type>(num_subtrees, layout);

	// Static fast-path proof. A traversal drains to empty, so a transient spill would already be
	// gone when check_fast_path runs later. This capacity check guarantees no spill occurs.
	if (topology.max_live_nodes >= tree_type::k_num_joblets_per_subtree * num_subtrees)
	{
		state.SkipWithError("The frontier does not fit, this row would not be measuring the fast path");
		return;
	}

	basic_worker_team_t<tree_type> team(num_threads, &tree);
	bench_accumulator_t accumulator;
	apply_domain_layout(team, tree, layout);

	// Bind adjacent workers to the same subtree instead of worker_team_t's modulo wrap. On Zen+,
	// thread pin order fills one CCX first, so groups of 2 or 4 stay inside one CCX.
	if (alias_group > 1)
	{
		for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
			team.context(thread_index).initialize(tree, thread_index / alias_group);
	}

	std::unique_ptr<dag_joblet_t[]> nodes(new dag_joblet_t[topology.num_nodes]);

	for (uint32_t index = 0; index < topology.num_nodes; ++index)
	{
		nodes[index].first_dependent = topology.first_dependent[index];
		nodes[index].num_dependents = topology.num_dependents[index];
	}

	// Per-column buffers aligned on page boundaries, with one untouched guard page between columns.
	// The reset pass below writes each column from its owner worker for cache and NUMA placement.
	//
	// Without the guard page, Zen+ hardware prefetch pulls the start of the next column into the
	// previous worker's cache. That prefetch creates cross-CCX coherence traffic (1.5x slower on
	// every fourth worker at 16KB and 64KB, and 10% to 36% slower overall). A 64- to 256-byte pad
	// is too short to stop the prefetcher.
	const uint32_t column_words = column_bytes / uint32_t(sizeof(uint64_t));
	std::unique_ptr<uint64_t[]> column_storage;
	uint64_t* column_data = nullptr;

	static constexpr uint32_t k_page_words = 4096 / sizeof(uint64_t);
	const uint32_t column_stride_words = column_words != 0 ? (column_words + k_page_words) : 0;

	if (column_words != 0)
	{
		column_storage.reset(new uint64_t[size_t(topology.width) * column_stride_words + k_page_words]);
		column_data = reinterpret_cast<uint64_t*>(align_to(reinterpret_cast<uintptr_t>(column_storage.get()), uintptr_t(4096)));

		// Nodes use layer-major layout, so node column equals index % width.
		for (uint32_t index = 0; index < topology.num_nodes; ++index)
		{
			nodes[index].column_data = column_data + size_t(index % topology.width) * column_stride_words;
			nodes[index].column_words = column_words;
			nodes[index].dispatch_fun = &dag_joblet_t::dispatch_column_data;
		}
	}

	std::atomic<bool> done{ false };
	std::atomic<bool> timed_out{ false };
	std::vector<uint64_t> ops_by_thread(num_threads, 0);
	std::vector<uint64_t> missed_by_thread(num_threads, 0);
	uint64_t previous_total_ops = 0;

	// One per thread, merged after the loop to avoid cache line contention on every dispatch.
	std::vector<publish_group_histogram_t> publish_groups(num_threads);

	// Keep the minimum traversal time because every round walks the same graph.
	double best_traversal_seconds = std::numeric_limits<double>::max();

	for (auto _ : state)
	{
		done.store(false, std::memory_order_relaxed);	// Relaxed: see memory-order note below
		timed_out.store(false, std::memory_order_relaxed);	// Relaxed: see memory-order note below

		// Untimed reset: each worker resets its own columns' in-degrees and warms its column buffers.
		team.run([&](uint32_t thread_index)
			{
				reset_pending_deps(nodes.get(), topology, thread_index, num_threads);

				// Touch each column from its owner worker so its lines start Modified in owner cache.
				for (uint32_t column = thread_index; column_words != 0 && column < topology.width; column += num_threads)
				{
					uint64_t* data = column_data + size_t(column) * column_stride_words;

					for (uint32_t word = 0; word < column_words; word += dag_joblet_t::k_column_data_words_per_line)
						data[word] += 1;
				}
			});

		// Kept to catch setup errors before work starts; cannot observe a transient spill that drained.
		check_fast_path(state, team);

		const double seconds = team.run([&](uint32_t thread_index)
			{
				auto& context = team.context(thread_index);
				auto policy = make_steal_policy<is_masked, is_timed>(tree, context, steal_setup, thread_index);

				// Read inside team.run() because team.deadline() updates only when the round starts.
				const bench_clock_t::time_point watchdog = team.deadline() + k_traversal_timeout;

				// Source submit stays inside the timed window (under 1% of nodes here).
				for (uint32_t index = thread_index; index < topology.num_sources; index += num_threads)
					policy.publish(nodes[index], joblet_priority_t::normal);

				// Compile-time branch so the unbatched arm executes the exact default loop.
				if (is_batched != 0)
				{
					run_dag_traversal<true, false, has_payload>(policy, nodes.get(), topology, weight, done, timed_out,
						publish_groups[thread_index], watchdog, ops_by_thread[thread_index],
						missed_by_thread[thread_index]);
				}
				else
				{
					run_dag_traversal<false, false, has_payload>(policy, nodes.get(), topology, weight, done, timed_out,
						publish_groups[thread_index], watchdog, ops_by_thread[thread_index],
						missed_by_thread[thread_index]);
				}
			});

		uint64_t total_ops = 0;
		for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
			total_ops += ops_by_thread[thread_index];

		if (total_ops - previous_total_ops != topology.num_nodes)
		{
			state.SkipWithError("The traversal did not visit every node");
			break;
		}

		if (timed_out.load(std::memory_order_relaxed))
		{
			state.SkipWithError("The traversal did not finish before the watchdog");
			break;
		}

		state.SetIterationTime(seconds);
		accumulator.add(seconds, topology.num_nodes);
		best_traversal_seconds = std::min(best_traversal_seconds, seconds);
		previous_total_ops = total_ops;
	}

	state.counters["traversal_us"] = best_traversal_seconds * 1.0e6;
	state.counters["thread_cv"] = coefficient_of_variation(ops_by_thread.data(), num_threads);
	state.counters["miss_pct"] = miss_percentage(missed_by_thread, ops_by_thread);

#if defined(JOBLET_CASCADE_STATS)
	// Per-node rates so shapes with different iteration counts compare directly. Timings from a
	// JOBLET_CASCADE_STATS build are not quotable because counters sit on the descent path.
	{
		const joblet_cascade_stats_t cascade = tree.get_cascade_stats();
		const double num_nodes = double(topology.num_nodes) * double(state.iterations());

		state.counters["pub_subtree_per_node"] = double(cascade.num_publish_to_subtree) / num_nodes;
		state.counters["pub_root_per_node"] = double(cascade.num_publish_to_root) / num_nodes;
		state.counters["clear_subtree_per_node"] = double(cascade.num_clear_to_subtree) / num_nodes;
		state.counters["clear_root_per_node"] = double(cascade.num_clear_to_root) / num_nodes;
	}
#endif

	publish_group_histogram_t merged_groups;
	for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
		merged_groups.merge(publish_groups[thread_index]);

	merged_groups.report(state);

	// Kept to catch setup errors; cannot observe a transient spill that already drained.
	check_fast_path(state, team);
	drain_tree(state, team);
	report_barrier_parks(state, team);

	accumulator.report(state);
}

// Memory order for done and timed_out across this file: both use relaxed loads and stores.
// Neither flag publishes payload data; worker_team_t's barrier (release fetch_add in signal_done
// and acquire load in wait_for_workers) orders all worker writes before the caller reads results.

static void bm_task_graph(benchmark::State& state)
{
	run_task_graph(state, uint32_t(state.range(0)), uint32_t(state.range(1)), uint32_t(state.range(2)), uint32_t(state.range(3)));
}

static void register_task_graph_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	for (int64_t shape_index = 0; shape_index < int64_t(k_num_dag_shapes); ++shape_index)
	{
		for (int64_t weight : { int64_t(0), int64_t(64) })
		{
			for (int64_t num_threads : { int64_t(1), max_threads / 2, max_threads })
			{
				if (num_threads < 1)
					continue;

				// Compare batch add against single adds. Unlike fork-join, a DAG dispatch knows its
				// ready successors only after all decrements finish, so the batch arm delays the
				// first publish. Read this beside pub_per_group.
				for (int64_t is_batched = 0; is_batched < 2; ++is_batched)
					bench->Args({ num_threads, shape_index, weight, is_batched });
			}
		}
	}

	bench->ArgNames({ "threads", "shape", "weight", "batched" });
	bench->UseManualTime();
}

BENCHMARK(bm_task_graph)->Apply(register_task_graph_sweep);

// Runs bm_task_graph over a domain tree against the default tree. See docs/benchmarks/topology.md.
//
// Four arms:
//  * single_domain: default tree_t, identical to bm_task_graph.
//  * multi_one_domain: multi-domain tree with all subtrees in one domain; measures domain overhead.
//  * multi_ccx: one domain per L3 (CCX on Zen+); top masks update only when a whole CCX empties or
//    refills, which measures domain savings.
//  * single_domain_grouped: default tree_t with the L3-grouped worker placement, which isolates
//    placement effects from the domain level above one thread per core.
template<class tree_type, domain_layout_kind_t layout_kind>
static void bm_domain_graph(benchmark::State& state)
{
	const uint32_t num_threads = uint32_t(state.range(0));
	const domain_layout_t layout = make_domain_layout(num_threads, layout_kind);
	const bool is_multi = joblet::joblet_impl::k_is_multi_domain<typename tree_type::settings_type>;
	const bool binds_layout = is_multi || layout_kind == domain_layout_kind_t::ccx;

	state.counters["domains"] = is_multi ? double(layout.domain_sizes.size()) : 0.0;

	run_task_graph<false, false, false, tree_type>(state, num_threads, uint32_t(state.range(1)), uint32_t(state.range(2)), 0, 1,
		nullptr, 0, binds_layout ? &layout : nullptr);
}

static void register_domain_graph_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	for (int64_t shape_index = 0; shape_index < int64_t(k_num_dag_shapes); ++shape_index)
	{
		for (int64_t weight : { int64_t(0), int64_t(64) })
		{
			for (int64_t num_threads : { max_threads / 2, max_threads })
			{
				if (num_threads < 2)
					continue;

				bench->Args({ num_threads, shape_index, weight });
			}
		}
	}

	bench->ArgNames({ "threads", "shape", "weight" });
	bench->UseManualTime();
}

BENCHMARK(bm_domain_graph<tree_t, domain_layout_kind_t::one_domain>)
	->Name("bm_domain_graph/topology:single_domain")
	->Apply(register_domain_graph_sweep);

BENCHMARK(bm_domain_graph<multi_tree_t, domain_layout_kind_t::one_domain>)
	->Name("bm_domain_graph/topology:multi_one_domain")
	->Apply(register_domain_graph_sweep);

BENCHMARK(bm_domain_graph<multi_tree_t, domain_layout_kind_t::ccx>)
	->Name("bm_domain_graph/topology:multi_ccx")
	->Apply(register_domain_graph_sweep);

BENCHMARK(bm_domain_graph<tree_t, domain_layout_kind_t::ccx>)
	->Name("bm_domain_graph/topology:single_domain_grouped")
	->Apply(register_domain_graph_sweep);

// Runs bm_task_graph with small groups of adjacent workers bound to one subtree.
//
// Shared subtrees stay non-empty longer and reduce root-mask writes, at the cost of subtree and
// leaf contention. On Zen+, groups of 2 or 4 stay inside one CCX; M1 does not pin threads, so
// groups there span P clusters at random. Groups stop at 4; full alias is bm_scaling_aliased.
static void bm_task_graph_alias(benchmark::State& state)
{
	run_task_graph(state, uint32_t(state.range(0)), uint32_t(state.range(1)), uint32_t(state.range(2)), 0, uint32_t(state.range(3)));
}

static void register_task_graph_alias_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	for (int64_t shape_index = 0; shape_index < int64_t(k_num_dag_shapes); ++shape_index)
	{
		for (int64_t weight : { int64_t(0), int64_t(64) })
		{
			for (int64_t num_threads : { max_threads / 2, max_threads })
			{
				for (int64_t group : { int64_t(1), int64_t(2), int64_t(4) })
				{
					if (num_threads >= group)
						bench->Args({ num_threads, shape_index, weight, group });
				}
			}
		}
	}

	bench->ArgNames({ "threads", "shape", "weight", "group" });
	bench->UseManualTime();
}

BENCHMARK(bm_task_graph_alias)->Apply(register_task_graph_alias_sweep);

//////////////////////////////////////////////////////////////////////////

// Runs bm_task_graph with masked try_remove and caller-supplied steal policies (see steal_arm_t in
// bench_steal_policy.h and docs/details/steal_order_policies.md).
//
// Compare columns against every_subtree as well as none: on Zen+, the masked walk costs 0.24ns
// more per miss than the unmasked walk. widen is a consecutive-miss count for arms 3 and 4, or a
// nanosecond wait converted to cycles outside the timed loop for arms 5 and 6 (0 for single-tier
// arms). Topology arms require Windows thread pin order; M1 does not pin threads.
static void bm_task_graph_steal(benchmark::State& state)
{
	const uint32_t num_threads = uint32_t(state.range(0));
	const uint32_t shape_index = uint32_t(state.range(1));
	const steal_arm_t arm = steal_arm_t(uint32_t(state.range(2)));
	const uint64_t widen = uint64_t(state.range(3));
	if (arm == steal_arm_t::none)
	{
		run_task_graph(state, num_threads, shape_index, 0, 0);
		return;
	}

	steal_setup_t steal_setup;
	if (!build_steal_setup(state, arm, widen, num_threads, steal_setup))
		return;

	if (is_timed_steal_arm(arm))
		run_task_graph<false, true, true>(state, num_threads, shape_index, 0, 0, 1, &steal_setup);
	else
		run_task_graph<false, true, false>(state, num_threads, shape_index, 0, 0, 1, &steal_setup);
}

// Runs bm_task_graph_steal with per-column writable data buffers (column_kb) so steals pay real
// cache-miss costs. Unlike thread-local payload buffers, each column owns its buffer across layers.
//
// Sizes stop at 256KB per column (128 * 256KB = 32MB, the Zen+ L3 size) so larger buffers do not
// saturate DRAM regardless of steal policy. column_kb 0 is the in-table control.
static void bm_task_graph_steal_data(benchmark::State& state)
{
	const uint32_t num_threads = uint32_t(state.range(0));
	const uint32_t shape_index = uint32_t(state.range(1));
	const uint32_t column_bytes = uint32_t(state.range(2)) * 1024;
	const steal_arm_t arm = steal_arm_t(uint32_t(state.range(3)));
	const uint64_t widen = uint64_t(state.range(4));

	if (arm == steal_arm_t::none)
	{
		run_task_graph(state, num_threads, shape_index, 0, 0, 1, nullptr, column_bytes);
		return;
	}

	steal_setup_t steal_setup;
	if (!build_steal_setup(state, arm, widen, num_threads, steal_setup))
		return;

	if (is_timed_steal_arm(arm))
		run_task_graph<false, true, true>(state, num_threads, shape_index, 0, 0, 1, &steal_setup, column_bytes);
	else
		run_task_graph<false, true, false>(state, num_threads, shape_index, 0, 0, 1, &steal_setup, column_bytes);
}

static void register_task_graph_steal_data_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	// independent has a fixed owner per column; stencil is the shape where narrow masks lose.
	for (int64_t shape_index : { int64_t(0), int64_t(1) })
	{
		for (int64_t column_kb : { int64_t(0), int64_t(16), int64_t(64), int64_t(256) })
		{
			for (int64_t num_threads : { max_threads / 2, max_threads })
			{
				if (num_threads >= 2)
					register_steal_data_columns(bench, { num_threads, shape_index, column_kb }, true);
			}
		}
	}

	bench->ArgNames({ "threads", "shape", "column_kb", "steal", "widen" });
	bench->UseManualTime();
}

BENCHMARK(bm_task_graph_steal_data)->Apply(register_task_graph_steal_data_sweep);

static void register_task_graph_steal_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	for (int64_t shape_index = 0; shape_index < int64_t(k_num_dag_shapes); ++shape_index)
	{
		for (int64_t num_threads : { max_threads / 2, max_threads })
		{
			if (num_threads < 1)
				continue;

			bench->Args({ num_threads, shape_index, int64_t(steal_arm_t::none), 0 });
			bench->Args({ num_threads, shape_index, int64_t(steal_arm_t::every_subtree), 0 });
			bench->Args({ num_threads, shape_index, int64_t(steal_arm_t::own_subtree), 0 });

			for (int64_t widen_misses : { int64_t(16), int64_t(256) })
			{
				bench->Args({ num_threads, shape_index, int64_t(steal_arm_t::own_then_every), widen_misses });

#if defined(_WIN32)
				bench->Args({ num_threads, shape_index, int64_t(steal_arm_t::topology), widen_misses });
#endif
			}

			// Brackets Silk's 1us steal wait (below, equal, above). At 32 threads on Zen+, an
			// independent traversal takes ~55us, so 4us is already ~7% of a traversal.
			for (int64_t widen_ns : { int64_t(250), int64_t(1000), int64_t(4000) })
			{
				bench->Args({ num_threads, shape_index, int64_t(steal_arm_t::own_then_every_timed), widen_ns });

#if defined(_WIN32)
				bench->Args({ num_threads, shape_index, int64_t(steal_arm_t::topology_timed), widen_ns });
#endif
			}
		}
	}

	bench->ArgNames({ "threads", "shape", "steal", "widen" });
	bench->UseManualTime();
}

BENCHMARK(bm_task_graph_steal)->Apply(register_task_graph_steal_sweep);

// Sweeps payload_kind_t on the independent shape; compare against bm_payload_inline.
static_assert(k_dag_shapes[0].pattern == dag_pattern_t::independent, "the payload rows run the independent shape");

[[maybe_unused]] static const bool k_task_graph_payload_rows = register_payload_rows("bm_task_graph_payload",
	[](benchmark::State& state, uint32_t weight) { run_task_graph<true>(state, uint32_t(state.range(0)), 0, weight, 0); });

//////////////////////////////////////////////////////////////////////////

// Runs bm_task_graph with a swept count of contended writes per dispatch (see write probe above).
// Sweeps only stencil and random to check whether contended-write slope depends on graph shape.
static void bm_task_graph_write_probe(benchmark::State& state)
{
	const uint32_t num_threads = uint32_t(state.range(0));
	const uint32_t shape_index = uint32_t(state.range(1));
	const uint32_t num_writes = uint32_t(state.range(2));
	const dag_shape_t& shape = k_dag_shapes[shape_index];

	const dag_topology_t topology = build_dag_topology(shape);

	tree_t tree(num_threads);

	if (topology.max_live_nodes >= tree_t::k_num_joblets_per_subtree * num_threads)
	{
		state.SkipWithError("The frontier does not fit, this row would not be measuring the fast path");
		return;
	}

	worker_team_t team(num_threads, &tree);
	bench_accumulator_t accumulator;

	std::unique_ptr<dag_joblet_t[]> nodes(new dag_joblet_t[topology.num_nodes]);

	const dag_joblet_t::dispatch_t probe = probe_dispatch_for(num_writes);

	for (uint32_t index = 0; index < topology.num_nodes; ++index)
	{
		nodes[index].first_dependent = topology.first_dependent[index];
		nodes[index].num_dependents = topology.num_dependents[index];
		nodes[index].dispatch_fun = probe;
	}

	std::atomic<bool> done{ false };
	std::atomic<bool> timed_out{ false };
	std::vector<uint64_t> ops_by_thread(num_threads, 0);
	std::vector<uint64_t> missed_by_thread(num_threads, 0);
	std::vector<publish_group_histogram_t> publish_groups(num_threads);
	uint64_t previous_total_ops = 0;

	double best_traversal_seconds = std::numeric_limits<double>::max();

	for (auto _ : state)
	{
		done.store(false, std::memory_order_relaxed);
		timed_out.store(false, std::memory_order_relaxed);

		team.run([&](uint32_t thread_index)
			{
				reset_pending_deps(nodes.get(), topology, thread_index, num_threads);
			});

		const double seconds = team.run([&](uint32_t thread_index)
			{
				thread_context_t& context = team.context(thread_index);
				joblet_scheduler_t policy{ tree, context };

				const bench_clock_t::time_point watchdog = team.deadline() + k_traversal_timeout;

				for (uint32_t index = thread_index; index < topology.num_sources; index += num_threads)
					policy.publish(nodes[index], joblet_priority_t::normal);

				run_dag_traversal(policy, nodes.get(), topology, uint32_t(0), done, timed_out,
					publish_groups[thread_index], watchdog, ops_by_thread[thread_index],
					missed_by_thread[thread_index]);
			});

		uint64_t total_ops = 0;
		for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
			total_ops += ops_by_thread[thread_index];

		if (total_ops - previous_total_ops != topology.num_nodes)
		{
			state.SkipWithError("The traversal did not visit every node");
			break;
		}

		if (timed_out.load(std::memory_order_relaxed))
		{
			state.SkipWithError("The traversal did not finish before the watchdog");
			break;
		}

		state.SetIterationTime(seconds);
		accumulator.add(seconds, topology.num_nodes);
		best_traversal_seconds = std::min(best_traversal_seconds, seconds);
		previous_total_ops = total_ops;
	}

	state.counters["traversal_us"] = best_traversal_seconds * 1.0e6;
	state.counters["miss_pct"] = miss_percentage(missed_by_thread, ops_by_thread);

	report_barrier_parks(state, team);
	accumulator.report(state);
}

static void register_write_probe_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	// Sweep stencil (1) and random (3) only.
	for (int64_t shape_index : { int64_t(1), int64_t(3) })
	{
		for (int64_t num_threads : { int64_t(1), max_threads / 2, max_threads })
		{
			if (num_threads < 1)
				continue;

			// Four points verify linearity; two points cannot separate a fixed cost from a slope.
			for (int64_t num_writes : { int64_t(0), int64_t(1), int64_t(2), int64_t(4) })
				bench->Args({ num_threads, shape_index, num_writes });
		}
	}

	bench->ArgNames({ "threads", "shape", "writes" });
	bench->UseManualTime();
}

BENCHMARK(bm_task_graph_write_probe)->Apply(register_write_probe_sweep);

//////////////////////////////////////////////////////////////////////////

// Measures scheduler visit order (same_layer_pct, next_layer_pct, mean_layer_stride) to compare
// against bm_tbb_q_graph_visit_order.
//
// Exists to inspect single-thread stencil versus random behavior where contention and cascades are
// absent: FIFO sweeps layers breadth-first (high same_layer), while joblet's allocation hint
// follows successors depth-first (high next_layer). Timings from this row are not quotable because
// each dispatch divides by layer width.
static void bm_task_graph_visit_order(benchmark::State& state)
{
	const uint32_t num_threads = uint32_t(state.range(0));
	const uint32_t shape_index = uint32_t(state.range(1));
	const dag_shape_t& shape = k_dag_shapes[shape_index];

	const dag_topology_t topology = build_dag_topology(shape);

	tree_t tree(num_threads);

	if (topology.max_live_nodes >= tree_t::k_num_joblets_per_subtree * num_threads)
	{
		state.SkipWithError("The frontier does not fit, this row would not be measuring the fast path");
		return;
	}

	worker_team_t team(num_threads, &tree);

	std::unique_ptr<dag_joblet_t[]> nodes(new dag_joblet_t[topology.num_nodes]);

	for (uint32_t index = 0; index < topology.num_nodes; ++index)
	{
		nodes[index].first_dependent = topology.first_dependent[index];
		nodes[index].num_dependents = topology.num_dependents[index];
	}

	std::atomic<bool> done{ false };
	std::atomic<bool> timed_out{ false };
	std::vector<uint64_t> ops_by_thread(num_threads, 0);
	std::vector<uint64_t> missed_by_thread(num_threads, 0);
	std::vector<publish_group_histogram_t> publish_groups(num_threads);
	std::vector<visit_order_t> order_by_thread(num_threads);

	for (auto _ : state)
	{
		done.store(false, std::memory_order_relaxed);
		timed_out.store(false, std::memory_order_relaxed);

		team.run([&](uint32_t thread_index)
			{
				reset_pending_deps(nodes.get(), topology, thread_index, num_threads);
			});

		const double seconds = team.run([&](uint32_t thread_index)
			{
				thread_context_t& context = team.context(thread_index);
				joblet_scheduler_t policy{ tree, context };

				const bench_clock_t::time_point watchdog = team.deadline() + k_traversal_timeout;

				for (uint32_t index = thread_index; index < topology.num_sources; index += num_threads)
					policy.publish(nodes[index], joblet_priority_t::normal);

				run_dag_traversal<false, true>(policy, nodes.get(), topology, uint32_t(0), done, timed_out,
					publish_groups[thread_index], watchdog, ops_by_thread[thread_index],
					missed_by_thread[thread_index], &order_by_thread[thread_index]);
			});

		if (timed_out.load(std::memory_order_relaxed))
		{
			state.SkipWithError("The traversal did not finish before the watchdog");
			break;
		}

		state.SetIterationTime(seconds);
	}

	report_visit_order(state, order_by_thread);
	state.counters["miss_pct"] = miss_percentage(missed_by_thread, ops_by_thread);

	report_barrier_parks(state, team);
}

static void register_visit_order_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	// Sweep all four shapes: independent and all_to_all serve as controls for stencil and random.
	for (int64_t shape_index = 0; shape_index < int64_t(k_num_dag_shapes); ++shape_index)
	{
		for (int64_t num_threads : { int64_t(1), max_threads / 2, max_threads })
		{
			if (num_threads >= 1)
				bench->Args({ num_threads, shape_index });
		}
	}

	bench->ArgNames({ "threads", "shape" });
	bench->UseManualTime();
}

BENCHMARK(bm_task_graph_visit_order)->Apply(register_visit_order_sweep);

//////////////////////////////////////////////////////////////////////////

// Measures add-to-dispatch hop latency on a single-node frontier (opposite of bm_priority_latency's
// saturated pool). High thread_cv is expected because adds land in the local subtree and the chain
// stays on one thread for long runs.
static void bm_task_graph_chain(benchmark::State& state)
{
	const uint32_t num_threads = uint32_t(state.range(0));
	const uint32_t weight = uint32_t(state.range(1));

	const dag_topology_t topology = build_chain_topology(k_chain_length);

	tree_t tree(num_threads);

	worker_team_t team(num_threads, &tree);
	bench_accumulator_t accumulator;

	std::unique_ptr<dag_joblet_t[]> nodes(new dag_joblet_t[topology.num_nodes]);

	for (uint32_t index = 0; index < topology.num_nodes; ++index)
	{
		nodes[index].first_dependent = topology.first_dependent[index];
		nodes[index].num_dependents = topology.num_dependents[index];
	}

	std::atomic<bool> done{ false };
	std::atomic<bool> timed_out{ false };

	// One histogram per thread, merged after the loop to avoid cache line contention on every hop.
	std::vector<latency_histogram_t> histograms(num_threads);
	std::vector<uint64_t> ops_by_thread(num_threads, 0);
	uint64_t previous_total_ops = 0;

	for (auto _ : state)
	{
		done.store(false, std::memory_order_relaxed);
		timed_out.store(false, std::memory_order_relaxed);

		const double seconds = team.run([&](uint32_t thread_index)
			{
				thread_context_t& context = team.context(thread_index);
				joblet_scheduler_t policy{ tree, context };

				// Read inside team.run() because team.deadline() updates only when the round starts.
				const bench_clock_t::time_point watchdog = team.deadline() + k_traversal_timeout;

				if (thread_index == 0)
				{
					nodes[0].issued_ns = now_ns();
					policy.publish(nodes[0], joblet_priority_t::normal);
				}

				run_chain_traversal(policy, nodes.get(), topology, weight, done, timed_out,
					histograms[thread_index], watchdog, ops_by_thread[thread_index]);
			});

		uint64_t total_ops = 0;
		for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
			total_ops += ops_by_thread[thread_index];

		if (total_ops - previous_total_ops != topology.num_nodes)
		{
			state.SkipWithError("The chain did not visit every node");
			break;
		}

		if (timed_out.load(std::memory_order_relaxed))
		{
			state.SkipWithError("The chain did not finish before the watchdog");
			break;
		}

		state.SetIterationTime(seconds);
		accumulator.add(seconds, topology.num_nodes);
		previous_total_ops = total_ops;
	}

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

static void register_task_graph_chain_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	// Weight 0 only so payload work does not dilute scheduler tail latency.
	for (int64_t num_threads = 1; num_threads <= max_threads; ++num_threads)
		bench->Args({ num_threads, 0 });

	bench->ArgNames({ "threads", "weight" });
	bench->UseManualTime();
}

BENCHMARK(bm_task_graph_chain)->Apply(register_task_graph_chain_sweep);

//////////////////////////////////////////////////////////////////////////

// Thread 0 samples tree.get_stats() every 256 dispatches instead of a dedicated poll thread.
// A separate poll thread would hold every leaf line Shared and oversubscribe cores at full width.
// 4096 was too coarse (about one sample per traversal at 8 threads); 256 catches sustained spills
// cheaply at 1 to 8 subtrees.
static constexpr uint32_t k_stats_sample_interval = 256;

namespace
{
	// Peak overflow stats written only by thread 0 inside run_task_graph_overflow_traversal.
	struct overflow_peaks_t
	{
		uint32_t min_free_entries = std::numeric_limits<uint32_t>::max();
		uint32_t max_spilled = 0;

		// Full snapshot at the moment max_spilled peaked so resident_*_pct counters stay coherent.
		tree_stats_t stats_at_max_spilled;
	};

	// Custom drain loop for bm_task_graph_overflow. Kept separate from run_dag_traversal because
	// thread 0 periodically samples tree.get_stats(), which queue policies do not support.
	void run_task_graph_overflow_traversal(thread_context_t& context, const worker_team_t& team,
		dag_joblet_t* nodes, const dag_topology_t& topology, std::atomic<bool>& done, std::atomic<bool>& timed_out,
		publish_group_histogram_t& groups, uint64_t& out_num_ops, overflow_peaks_t* peaks)
	{
		tree_t& tree = *team.tree();

		const bench_clock_t::time_point watchdog = team.deadline() + k_traversal_timeout;
		uint64_t num_ops = 0;
		uint32_t num_misses = 0;
		uint32_t num_since_sample = 0;

		while (!done.load(std::memory_order_relaxed))
		{
			joblet_t* removed = tree.try_remove(context);

			if (removed == nullptr) [[unlikely]]
			{
				cpu_relax();

				if (++num_misses >= k_watchdog_check_interval)
				{
					num_misses = 0;
					if (bench_clock_t::now() >= watchdog)
					{
						timed_out.store(true, std::memory_order_relaxed);
						done.store(true, std::memory_order_relaxed);
						break;
					}
				}
				continue;
			}

			num_misses = 0;
			dag_joblet_t& node = *to_bench_joblet<dag_joblet_t>(removed);
			const uint32_t index = uint32_t(&node - nodes);

			node.dispatch();

			// Successors that this dispatch made ready.
			uint32_t num_published = 0;

			for (uint32_t offset = 0; offset < node.num_dependents; ++offset)
			{
				dag_joblet_t& dependent = nodes[topology.dependent_indices[node.first_dependent + offset]];

				if (dependent.num_pending_deps.fetch_sub(1, std::memory_order_acq_rel) == 1)
				{
					tree.add(context, dependent, uint32_t(dependent.priority));
					++num_published;
				}
			}

			if (num_published != 0)
				groups.add(num_published);

			++num_ops;

			if (peaks != nullptr && ++num_since_sample >= k_stats_sample_interval)
			{
				num_since_sample = 0;

				const tree_stats_t stats = tree.get_stats();

				peaks->min_free_entries = std::min(peaks->min_free_entries, stats.num_free_entries);

				if (stats.num_spilled_joblets >= peaks->max_spilled)
				{
					peaks->max_spilled = stats.num_spilled_joblets;
					peaks->stats_at_max_spilled = stats;
				}
			}

			if (index == topology.sink_index) [[unlikely]]
			{
				done.store(true, std::memory_order_relaxed);
				break;
			}
		}

		out_num_ops += num_ops;
	}
}

// Runs a wide DAG whose frontier overflows a smaller tree (4096 * num_subtrees capacity) to test
// concurrent spill and priority eviction under live load. The visit-count check proves concurrent
// spill and eviction strand no nodes.
//
// Mix 0 (all normal) is the pure-spill control because no add can find a lower-priority victim.
// Mixes 1 and 2 carry low-priority nodes that higher-priority adds can evict.
//
// Only evicted_per_node (from a -eviction_stats build) separates eviction from plain spill.
// resident_low_pct reflects strict priority drain enrichment, not eviction. Priorities are fixed
// per node index in the untimed reset pass so every round walks the same graph.
static void run_task_graph_overflow_benchmark(benchmark::State& state, uint32_t num_threads,
	uint32_t num_subtrees, uint32_t mix_index, const dag_shape_t& shape)
{
	const priority_mix_t& mix = k_priority_mixes[mix_index];

	const dag_topology_t topology = build_dag_topology(shape);

	tree_t tree(num_subtrees);

	worker_team_t team(num_threads, &tree);
	bench_accumulator_t accumulator;

	std::unique_ptr<dag_joblet_t[]> nodes(new dag_joblet_t[topology.num_nodes]);

	for (uint32_t index = 0; index < topology.num_nodes; ++index)
	{
		nodes[index].first_dependent = topology.first_dependent[index];
		nodes[index].num_dependents = topology.num_dependents[index];
	}

	std::atomic<bool> done{ false };
	std::atomic<bool> timed_out{ false };
	std::vector<uint64_t> ops_by_thread(num_threads, 0);
	uint64_t previous_total_ops = 0;

	// One per thread, merged after the loop to avoid cache line contention.
	std::vector<publish_group_histogram_t> publish_groups(num_threads);

	double best_traversal_seconds = std::numeric_limits<double>::max();
	overflow_peaks_t peaks;

	for (auto _ : state)
	{
		done.store(false, std::memory_order_relaxed);
		timed_out.store(false, std::memory_order_relaxed);

		// Untimed reset: each worker resets its own nodes' in-degree and fixed priority.
		team.run([&](uint32_t thread_index)
			{
				for_each_reset_node(topology, thread_index, num_threads, [&](uint32_t index)
					{
						nodes[index].num_pending_deps.store(topology.in_degree[index], std::memory_order_relaxed);
						nodes[index].priority = node_priority(mix, index);
					});
			});

		// Omit check_fast_path because this row overflows the tree by design.

		const double seconds = team.run([&](uint32_t thread_index)
			{
				thread_context_t& context = team.context(thread_index);

				for (uint32_t index = thread_index; index < topology.num_sources; index += num_threads)
					tree.add(context, nodes[index], uint32_t(nodes[index].priority));

				run_task_graph_overflow_traversal(context, team, nodes.get(), topology, done, timed_out,
					publish_groups[thread_index], ops_by_thread[thread_index],
					thread_index == 0 ? &peaks : nullptr);
			});

		uint64_t total_ops = 0;
		for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
			total_ops += ops_by_thread[thread_index];

		if (total_ops - previous_total_ops != topology.num_nodes)
		{
			state.SkipWithError("The traversal did not visit every node");
			break;
		}

		if (timed_out.load(std::memory_order_relaxed))
		{
			state.SkipWithError("The traversal did not finish before the watchdog");
			break;
		}

		state.SetIterationTime(seconds);
		accumulator.add(seconds, topology.num_nodes);
		best_traversal_seconds = std::min(best_traversal_seconds, seconds);
		previous_total_ops = total_ops;
	}

	state.counters["traversal_us"] = best_traversal_seconds * 1.0e6;
	state.counters["min_free_entries"] = double(peaks.min_free_entries);
	state.counters["max_spilled"] = double(peaks.max_spilled);
	state.counters["spill_pct"] = 100.0 * double(peaks.max_spilled) / double(topology.num_nodes);
	state.counters["thread_cv"] = coefficient_of_variation(ops_by_thread.data(), num_threads);

#if defined(JOBLET_CASCADE_STATS)
	// Per-node cascade rates for wide frontiers. Timings from a JOBLET_CASCADE_STATS build are not
	// quotable because counters sit on the descent path.
	{
		const joblet_cascade_stats_t cascade = tree.get_cascade_stats();
		const double num_nodes = double(topology.num_nodes) * double(state.iterations());

		state.counters["pub_subtree_per_node"] = double(cascade.num_publish_to_subtree) / num_nodes;
		state.counters["pub_root_per_node"] = double(cascade.num_publish_to_root) / num_nodes;
		state.counters["clear_subtree_per_node"] = double(cascade.num_clear_to_subtree) / num_nodes;
		state.counters["clear_root_per_node"] = double(cascade.num_clear_to_root) / num_nodes;
	}
#endif

#if defined(JOBLET_EVICTION_STATS)
	// Cumulative eviction rate per node across all iterations (warmup included). Present only in a
	// -eviction_stats build; read timings from an ordinary build instead.
	state.counters["evicted_per_node"] = double(tree.get_stats().num_evictions) / (double(topology.num_nodes) * double(state.iterations()));
#endif

	// Resident priority share at peak spill. Reflects strict priority drain enrichment, not eviction.
	const tree_stats_t& stats = peaks.stats_at_max_spilled;
	const double num_resident = double(std::max(stats.num_total_joblets, 1u));

	state.counters["resident_realtime_pct"] = 100.0 * double(stats.num_joblets[uint32_t(joblet_priority_t::realtime)]) / num_resident;
	state.counters["resident_high_pct"] = 100.0 * double(stats.num_joblets[uint32_t(joblet_priority_t::high)]) / num_resident;
	state.counters["resident_normal_pct"] = 100.0 * double(stats.num_joblets[uint32_t(joblet_priority_t::normal)]) / num_resident;
	state.counters["resident_low_pct"] = 100.0 * double(stats.num_joblets[uint32_t(joblet_priority_t::low)]) / num_resident;

	publish_group_histogram_t merged_groups;
	for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
		merged_groups.merge(publish_groups[thread_index]);

	merged_groups.report(state);

	drain_tree(state, team);
	report_barrier_parks(state, team);

	accumulator.report(state);
}

static void bm_task_graph_overflow(benchmark::State& state)
{
	run_task_graph_overflow_benchmark(state,
		uint32_t(state.range(0)),
		uint32_t(state.range(1)),
		uint32_t(state.range(2)),
		k_wide_dag_shape);
}

static void bm_task_graph_wide(benchmark::State& state)
{
	run_task_graph_overflow_benchmark(state,
		uint32_t(state.range(0)),
		uint32_t(state.range(1)),
		uint32_t(state.range(2)),
		k_wide_dag_shapes[uint32_t(state.range(3))]);
}

static void register_task_graph_overflow_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	for (int64_t num_threads : { max_threads / 2, max_threads })
	{
		if (num_threads < 1)
			continue;

		for (int64_t mix_index = 0; mix_index < int64_t(k_num_priority_mixes); ++mix_index)
		{
			// Brackets the overflow threshold: num_threads fits (fast-path control), num_threads / 2
			// partially overflows, and 1 forces heavy contention on the single spill list.
			for (int64_t num_subtrees : { num_threads, num_threads / 2, int64_t(1) })
			{
				if (num_subtrees >= 1)
					bench->Args({ num_threads, num_subtrees, mix_index });
			}
		}
	}

	bench->ArgNames({ "threads", "subtrees", "mix" });
	bench->UseManualTime();
}

static void register_task_graph_wide_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	for (int64_t shape_index = 0; shape_index < int64_t(k_num_wide_dag_shapes); ++shape_index)
	{
		for (int64_t num_threads : { max_threads / 2, max_threads })
		{
			if (num_threads < 1)
				continue;

			for (int64_t mix_index = 0; mix_index < int64_t(k_num_priority_mixes); ++mix_index)
			{
				for (int64_t num_subtrees : { num_threads, num_threads / 2, int64_t(1) })
				{
					if (num_subtrees >= 1)
						bench->Args({ num_threads, num_subtrees, mix_index, shape_index });
				}
			}
		}
	}

	bench->ArgNames({ "threads", "subtrees", "mix", "shape" });
	bench->UseManualTime();
}

BENCHMARK(bm_task_graph_overflow)->Apply(register_task_graph_overflow_sweep);
BENCHMARK(bm_task_graph_wide)->Apply(register_task_graph_wide_sweep);
