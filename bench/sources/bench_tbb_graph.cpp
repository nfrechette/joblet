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

// Comparison benchmarks for bench_task_graph.cpp and bench_fork_join.cpp against oneTBB.
// Runs the same DAG and fork-join topologies on tbb::flow::graph, tbb::task_group, and the four
// queue policies. Compiles out unless JOBLET_BENCH_COMPARE_TBB is defined via make.py -compare_tbb.
//
// Work Contracts has no rows here because work_contract has no graph edge, join counter, or
// continuation primitive.

#if defined(JOBLET_BENCH_COMPARE_TBB)

#include "bench_graph_workload.h"
#include "bench_tbb_utils.h"
#include "bench_utils.h"

#include <oneapi/tbb/flow_graph.h>
#include <oneapi/tbb/task_arena.h>
#include <oneapi/tbb/task_group.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <type_traits>
#include <vector>

using namespace joblet;
using namespace joblet_bench;

// Matches bench_task_graph.cpp. Fork-join node counts and wide DAG shapes come from
// bench_graph_workload.h so both comparison arms traverse identical topologies.
static constexpr uint32_t k_chain_length = 2048;

// Watchdog timeout shared with bench_task_graph.cpp and bench_fork_join.cpp so a stalled queue
// traversal fails cleanly instead of a hang.
static constexpr std::chrono::seconds k_traversal_timeout{ 30 };

//////////////////////////////////////////////////////////////////////////
// Thread ownership
//
// A DAG or fork-join tree starts from one origin thread, so these benchmarks use worker_team_t(1)
// with a task_arena(num_threads, 1). Slot 0 is reserved for the origin thread and oneTBB creates
// num_threads - 1 workers for fan-out. tbb_qos_observer_t raises worker QoS to match worker_team_t.

namespace
{
	// Shared timestamp link for bm_tbb_graph_chain, isolated on its own cache line.
	struct alignas(k_false_sharing_size) chain_link_t
	{
		std::atomic<int64_t> issued_ns{ 0 };
	};

	// Recursive fork-join body for tbb::task_group.
	//
	// Each fork point with two or more children uses its own local task_group. A single shared
	// task_group deadlocks because task_group::wait() blocks on all tasks in the group rather than
	// only this node's children. Single-child nodes iterate in place to avoid an unnecessary task
	// spawn and wait frame.
	void run_tbb_fork_node(const fork_topology_t& topology, uint32_t node_index, uint32_t weight,
		padded_counter_t* counters)
	{
		for (;;)
		{
			if (topology.num_children[node_index] == 0)
			{
				// Leaf node: run work directly without a task_group.
				spin(weight);
				bump(counters[slot_index()]);
				return;
			}

			if (topology.num_children[node_index] == 1)
			{
				// Single-child continuation: step directly to the child in this frame.
				spin(weight);
				bump(counters[slot_index()]);
				node_index = topology.first_child[node_index];
				continue;
			}

			break;
		}

		tbb::task_group group;

		for (uint32_t offset = 0; offset < topology.num_children[node_index]; ++offset)
		{
			const uint32_t child = topology.first_child[node_index] + offset;

			group.run([&topology, child, weight, counters]()
				{
					run_tbb_fork_node(topology, child, weight, counters);
				});
		}

		group.wait();

		spin(weight);

		// Count one op per node. Compare traversal_us across arms, not ns_per_op, because joblet
		// dispatches internal nodes twice (fork and join).
		bump(counters[slot_index()]);
	}
}

//////////////////////////////////////////////////////////////////////////

// Measures bm_task_graph DAG shapes on tbb::flow::graph.
//
// Build the graph once inside arena.execute so tbb::flow::graph binds to this arena rather than
// the default arena, then call g->reset() between iterations.
static void bm_tbb_graph_dag(benchmark::State& state)
{
	const uint32_t num_threads = uint32_t(state.range(0));
	const uint32_t shape_index = uint32_t(state.range(1));
	const uint32_t weight = uint32_t(state.range(2));
	const dag_shape_t& shape = k_dag_shapes[shape_index];

	const dag_topology_t topology = build_dag_topology(shape);

	worker_team_t team(1);
	bench_accumulator_t accumulator;

	tbb::task_arena arena(int(num_threads), 1);
	tbb_qos_observer_t observer(arena);

	std::unique_ptr<padded_counter_t[]> counters(new padded_counter_t[num_threads]);

	std::unique_ptr<tbb::flow::graph> g;
	std::vector<std::unique_ptr<tbb::flow::continue_node<tbb::flow::continue_msg>>> nodes(topology.num_nodes);

	arena.execute([&]()
		{
			g.reset(new tbb::flow::graph());

			const auto body = [&counters, weight](const tbb::flow::continue_msg&)
				{
					spin(weight);
					bump(counters[slot_index()]);
				};

			for (uint32_t index = 0; index < topology.num_nodes; ++index)
				nodes[index].reset(new tbb::flow::continue_node<tbb::flow::continue_msg>(*g, body));

			for (uint32_t index = 0; index < topology.num_nodes; ++index)
			{
				for (uint32_t offset = 0; offset < topology.num_dependents[index]; ++offset)
				{
					const uint32_t dependent = topology.dependent_indices[topology.first_dependent[index] + offset];
					tbb::flow::make_edge(*nodes[index], *nodes[dependent]);
				}
			}
		});

	uint64_t previous_total_ops = 0;
	double best_traversal_seconds = std::numeric_limits<double>::max();

	for (auto _ : state)
	{
		const double seconds = team.run([&](uint32_t)
			{
				arena.execute([&]()
					{
						for (uint32_t index = 0; index < topology.num_sources; ++index)
							nodes[index]->try_put(tbb::flow::continue_msg());

						g->wait_for_all();
					});
			});

		const uint64_t total_ops = total_of(counters.get(), num_threads);

		state.SetIterationTime(seconds);
		accumulator.add(seconds, total_ops - previous_total_ops);
		best_traversal_seconds = std::min(best_traversal_seconds, seconds);
		previous_total_ops = total_ops;

		// Reset graph node state outside the timer for reuse in the next iteration.
		arena.execute([&]() { g->reset(); });
	}

	state.counters["traversal_us"] = best_traversal_seconds * 1.0e6;

	const std::vector<uint64_t> ops = ops_by_slot(counters.get(), num_threads);
	state.counters["thread_cv"] = coefficient_of_variation(ops.data(), num_threads);

	report_barrier_parks(state, team);
	accumulator.report(state);
}

static void register_tbb_graph_dag_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	// Keep argument names and order identical to bm_task_graph so merged tables align.
	for (int64_t shape_index = 0; shape_index < int64_t(k_num_dag_shapes); ++shape_index)
	{
		for (int64_t weight : { int64_t(0), int64_t(64) })
		{
			for (int64_t num_threads : { int64_t(1), max_threads / 2, max_threads })
			{
				if (num_threads >= 1)
					bench->Args({ num_threads, shape_index, weight });
			}
		}
	}

	bench->ArgNames({ "threads", "shape", "weight" });
	bench->UseManualTime();
}

BENCHMARK(bm_tbb_graph_dag)->Apply(register_tbb_graph_dag_sweep);

//////////////////////////////////////////////////////////////////////////

// Measures serial chain hop latency on tbb::flow::graph, as the counterpart to bm_task_graph_chain.
//
// Because tbb::flow::graph dispatches the successor after the predecessor body returns, each body
// writes issued_ns at its end. This excludes runtime overhead between body return and the next
// put, so this measurement is a lower bound relative to joblet's full submission latency.
static void bm_tbb_graph_chain(benchmark::State& state)
{
	const uint32_t num_threads = uint32_t(state.range(0));
	const uint32_t weight = uint32_t(state.range(1));

	const dag_topology_t topology = build_chain_topology(k_chain_length);

	worker_team_t team(1);
	bench_accumulator_t accumulator;

	tbb::task_arena arena(int(num_threads), 1);
	tbb_qos_observer_t observer(arena);

	chain_link_t link;

	// One histogram per slot to prevent cache-line contention on every hop.
	std::vector<latency_histogram_t> histograms(num_threads);

	std::unique_ptr<tbb::flow::graph> g;
	std::vector<std::unique_ptr<tbb::flow::continue_node<tbb::flow::continue_msg>>> nodes(topology.num_nodes);

	arena.execute([&]()
		{
			g.reset(new tbb::flow::graph());

			const auto body = [&link, &histograms, weight](const tbb::flow::continue_msg&)
				{
					// Acquire pairs with the predecessor's release store of issued_ns.
					const int64_t dispatched_ns = now_ns();
					histograms[slot_index()].add(
						double(dispatched_ns - link.issued_ns.load(std::memory_order_acquire)));

					spin(weight);

					// Release so the successor's acquire load observes this timestamp.
					link.issued_ns.store(now_ns(), std::memory_order_release);
				};

			for (uint32_t index = 0; index < topology.num_nodes; ++index)
				nodes[index].reset(new tbb::flow::continue_node<tbb::flow::continue_msg>(*g, body));

			for (uint32_t index = 0; index + 1 < topology.num_nodes; ++index)
				tbb::flow::make_edge(*nodes[index], *nodes[index + 1]);
		});

	for (auto _ : state)
	{
		const double seconds = team.run([&](uint32_t)
			{
				arena.execute([&]()
					{
						// Record timestamp immediately before the source put.
						link.issued_ns.store(now_ns(), std::memory_order_release);
						nodes[0]->try_put(tbb::flow::continue_msg());

						g->wait_for_all();
					});
			});

		state.SetIterationTime(seconds);
		accumulator.add(seconds, topology.num_nodes);

		arena.execute([&]() { g->reset(); });
	}

	latency_histogram_t merged;
	for (uint32_t index = 0; index < num_threads; ++index)
		merged.merge(histograms[index]);

	merged.report(state);

	report_barrier_parks(state, team);
	accumulator.report(state);
}

static void register_tbb_graph_chain_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	for (int64_t num_threads = 1; num_threads <= max_threads; ++num_threads)
		bench->Args({ num_threads, 0 });

	bench->ArgNames({ "threads", "weight" });
	bench->UseManualTime();
}

BENCHMARK(bm_tbb_graph_chain)->Apply(register_tbb_graph_chain_sweep);

//////////////////////////////////////////////////////////////////////////

// Measures bm_fork_join on recursive tbb::task_group over the same flat topology arrays.
//
// TBB blocks a call frame per internal node inside task_group::wait(), whereas joblet dispatches
// internal nodes twice (fork and join). Compare traversal_us across arms and ns_per_op only within
// one arm. No reset pass is needed because recursion holds no per-node mutable state.
static void bm_tbb_fork_join(benchmark::State& state)
{
	const uint32_t num_threads = uint32_t(state.range(0));
	const uint32_t shape_index = uint32_t(state.range(1));
	const uint32_t branching = uint32_t(state.range(2));
	const uint32_t weight = uint32_t(state.range(3));
	const bool is_balanced = (shape_index == 0);

	const fork_topology_t topology = build_fork_topology(is_balanced, branching, k_fork_nodes_per_thread * num_threads);

	worker_team_t team(1);
	bench_accumulator_t accumulator;

	tbb::task_arena arena(int(num_threads), 1);
	tbb_qos_observer_t observer(arena);

	std::unique_ptr<padded_counter_t[]> counters(new padded_counter_t[num_threads]);

	uint64_t previous_total_ops = 0;
	double best_traversal_seconds = std::numeric_limits<double>::max();

	for (auto _ : state)
	{
		const double seconds = team.run([&](uint32_t)
			{
				arena.execute([&]()
					{
						run_tbb_fork_node(topology, 0, weight, counters.get());
					});
			});

		const uint64_t total_ops = total_of(counters.get(), num_threads);

		state.SetIterationTime(seconds);
		accumulator.add(seconds, total_ops - previous_total_ops);
		best_traversal_seconds = std::min(best_traversal_seconds, seconds);
		previous_total_ops = total_ops;
	}

	state.counters["traversal_us"] = best_traversal_seconds * 1.0e6;

	const std::vector<uint64_t> ops = ops_by_slot(counters.get(), num_threads);
	state.counters["thread_cv"] = coefficient_of_variation(ops.data(), num_threads);

	report_barrier_parks(state, team);
	accumulator.report(state);
}

static void register_tbb_fork_join_sweep(benchmark::internal::Benchmark* bench)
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
					if (num_threads >= 1)
						bench->Args({ num_threads, shape_index, branching, weight });
				}
			}
		}
	}

	bench->ArgNames({ "threads", "shape", "branching", "weight" });
	bench->UseManualTime();
}

BENCHMARK(bm_tbb_fork_join)->Apply(register_tbb_fork_join_sweep);

//////////////////////////////////////////////////////////////////////////
// Queue policy arms
//
// Runs the four queue policies from bench_tbb_utils.h through the shared drain-loop templates in
// bench_graph_workload.h on worker_team_t threads. Unlike the flow graph and task_group arms above,
// these workers stay hot and spin on empty pops, which matches joblet's worker model directly.
//
// DAG, fork-join, and chain rows submit only normal priority, so per_priority_queue_t scans three
// empty priority levels on every pop, while masked_priority_queue_t skips them via its bit mask.
// bm_tbb_q_graph_overflow and bm_tbb_q_graph_wide exercise multiple live priorities.
//
// Queues are unbounded and never spill or evict, so tree spill counters are omitted.

// Measures bm_task_graph DAG shapes on a queue policy through the shared drain loop.
// Set has_payload to true for payload rows (see spin_job).
template<typename QueueT, bool has_payload = false>
static void run_tbb_q_graph_dag(benchmark::State& state, uint32_t num_threads, uint32_t shape_index, uint32_t weight)
{
	const dag_shape_t& shape = k_dag_shapes[shape_index];

	const dag_topology_t topology = build_dag_topology(shape);

	worker_team_t team(num_threads);
	bench_accumulator_t accumulator;

	std::unique_ptr<dag_joblet_t[]> nodes(new dag_joblet_t[topology.num_nodes]);

	for (uint32_t index = 0; index < topology.num_nodes; ++index)
	{
		nodes[index].first_dependent = topology.first_dependent[index];
		nodes[index].num_dependents = topology.num_dependents[index];
	}

	QueueT queue(num_threads, num_threads);

	std::atomic<bool> done{ false };
	std::atomic<bool> timed_out{ false };
	std::vector<uint64_t> ops_by_thread(num_threads, 0);
	std::vector<uint64_t> missed_by_thread(num_threads, 0);

	// One publish-group histogram per thread to compare publish batch sizes against joblet.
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
				queue_scheduler_t<QueueT> policy{ queue, thread_index };

				// Read team.deadline() inside run() after the round starts.
				const bench_clock_t::time_point watchdog = team.deadline() + k_traversal_timeout;

				for (uint32_t index = thread_index; index < topology.num_sources; index += num_threads)
					policy.publish(nodes[index], joblet_priority_t::normal);

				run_dag_traversal<false, false, has_payload>(policy, nodes.get(), topology, weight, done, timed_out,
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
	state.counters["thread_cv"] = coefficient_of_variation(ops_by_thread.data(), num_threads);
	state.counters["miss_pct"] = miss_percentage(missed_by_thread, ops_by_thread);

	publish_group_histogram_t merged_groups;
	for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
		merged_groups.merge(publish_groups[thread_index]);

	merged_groups.report(state);

	report_barrier_parks(state, team);
	accumulator.report(state);
}

template<typename QueueT>
static void bm_tbb_q_graph_dag(benchmark::State& state)
{
	run_tbb_q_graph_dag<QueueT>(state, uint32_t(state.range(0)), uint32_t(state.range(1)), uint32_t(state.range(2)));
}

template<typename QueueT>
static void register_tbb_q_graph_dag_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	// Keep argument names and order identical to bm_task_graph so merged tables align.
	for (int64_t shape_index = 0; shape_index < int64_t(k_num_dag_shapes); ++shape_index)
	{
		for (int64_t weight : { int64_t(0), int64_t(64) })
		{
			for (int64_t num_threads : { int64_t(1), max_threads / 2, max_threads })
			{
				if (num_threads >= 1)
					bench->Args({ num_threads, shape_index, weight });
			}
		}
	}

	bench->ArgNames({ "threads", "shape", "weight" });
	bench->UseManualTime();
}

BENCHMARK(bm_tbb_q_graph_dag<shared_queue_t>)->Apply(register_tbb_q_graph_dag_sweep<shared_queue_t>)->Name("bm_tbb_q_graph_dag/queues:shared");
BENCHMARK(bm_tbb_q_graph_dag<per_thread_queue_t>)->Apply(register_tbb_q_graph_dag_sweep<per_thread_queue_t>)->Name("bm_tbb_q_graph_dag/queues:per_thread");
BENCHMARK(bm_tbb_q_graph_dag<per_priority_queue_t>)->Apply(register_tbb_q_graph_dag_sweep<per_priority_queue_t>)->Name("bm_tbb_q_graph_dag/queues:per_priority");
BENCHMARK(bm_tbb_q_graph_dag<masked_priority_queue_t>)->Apply(register_tbb_q_graph_dag_sweep<masked_priority_queue_t>)->Name("bm_tbb_q_graph_dag/queues:masked");

// Control arm for bm_task_graph_payload on per_thread_queue_t, which has no priority overhead.
[[maybe_unused]] static const bool k_tbb_q_graph_dag_payload_rows = register_payload_rows("bm_tbb_q_graph_dag_payload/queues:per_thread",
	[](benchmark::State& state, uint32_t weight) { run_tbb_q_graph_dag<per_thread_queue_t, true>(state, uint32_t(state.range(0)), 0, weight); });

//////////////////////////////////////////////////////////////////////////

// Control arm for bm_task_graph_visit_order on per_thread_queue_t.
// Measures FIFO visit order on the same DAG shapes to compare cache locality against joblet.
static void bm_tbb_q_graph_visit_order(benchmark::State& state)
{
	const uint32_t num_threads = uint32_t(state.range(0));
	const uint32_t shape_index = uint32_t(state.range(1));
	const dag_shape_t& shape = k_dag_shapes[shape_index];

	const dag_topology_t topology = build_dag_topology(shape);

	worker_team_t team(num_threads, nullptr);
	per_thread_queue_t queue(num_threads, num_threads);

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
				queue_scheduler_t<per_thread_queue_t> policy{ queue, thread_index };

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

static void register_tbb_q_visit_order_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	// Match bm_task_graph_visit_order sweep so comparison columns align.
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

BENCHMARK(bm_tbb_q_graph_visit_order)->Apply(register_tbb_q_visit_order_sweep)->Name("bm_tbb_q_graph_visit_order/queues:per_thread");

//////////////////////////////////////////////////////////////////////////

// Measures serial chain hop latency on the four queue policies, as the counterpart to
// bm_task_graph_chain. Because idle queue workers spin on empty pops as joblet workers do, this
// arm separates the cost of idle spin from joblet's tree descent.
template<typename QueueT>
static void bm_tbb_q_graph_chain(benchmark::State& state)
{
	const uint32_t num_threads = uint32_t(state.range(0));
	const uint32_t weight = uint32_t(state.range(1));

	const dag_topology_t topology = build_chain_topology(k_chain_length);

	worker_team_t team(num_threads);
	bench_accumulator_t accumulator;

	std::unique_ptr<dag_joblet_t[]> nodes(new dag_joblet_t[topology.num_nodes]);

	for (uint32_t index = 0; index < topology.num_nodes; ++index)
	{
		nodes[index].first_dependent = topology.first_dependent[index];
		nodes[index].num_dependents = topology.num_dependents[index];
	}

	QueueT queue(num_threads, num_threads);

	std::atomic<bool> done{ false };
	std::atomic<bool> timed_out{ false };

	// One histogram per thread to prevent cache-line contention on every hop.
	std::vector<latency_histogram_t> histograms(num_threads);
	std::vector<uint64_t> ops_by_thread(num_threads, 0);
	uint64_t previous_total_ops = 0;

	for (auto _ : state)
	{
		done.store(false, std::memory_order_relaxed);
		timed_out.store(false, std::memory_order_relaxed);

		const double seconds = team.run([&](uint32_t thread_index)
			{
				queue_scheduler_t<QueueT> policy{ queue, thread_index };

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

	report_barrier_parks(state, team);
	accumulator.report(state);
}

template<typename QueueT>
static void register_tbb_q_graph_chain_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	for (int64_t num_threads = 1; num_threads <= max_threads; ++num_threads)
		bench->Args({ num_threads, 0 });

	bench->ArgNames({ "threads", "weight" });
	bench->UseManualTime();
}

BENCHMARK(bm_tbb_q_graph_chain<shared_queue_t>)->Apply(register_tbb_q_graph_chain_sweep<shared_queue_t>)->Name("bm_tbb_q_graph_chain/queues:shared");
BENCHMARK(bm_tbb_q_graph_chain<per_thread_queue_t>)->Apply(register_tbb_q_graph_chain_sweep<per_thread_queue_t>)->Name("bm_tbb_q_graph_chain/queues:per_thread");
BENCHMARK(bm_tbb_q_graph_chain<per_priority_queue_t>)->Apply(register_tbb_q_graph_chain_sweep<per_priority_queue_t>)->Name("bm_tbb_q_graph_chain/queues:per_priority");
BENCHMARK(bm_tbb_q_graph_chain<masked_priority_queue_t>)->Apply(register_tbb_q_graph_chain_sweep<masked_priority_queue_t>)->Name("bm_tbb_q_graph_chain/queues:masked");

//////////////////////////////////////////////////////////////////////////

// Measures bm_fork_join on the four queue policies.
//
// This benchmark omits an aliased axis because the policy name already selects the queue count:
// shared_queue_t uses one queue, and the other policies use one queue per thread.
template<typename QueueT>
static void bm_tbb_q_fork_join(benchmark::State& state)
{
	const uint32_t num_threads = uint32_t(state.range(0));
	const uint32_t shape_index = uint32_t(state.range(1));
	const uint32_t branching = uint32_t(state.range(2));
	const uint32_t weight = uint32_t(state.range(3));
	const bool is_balanced = (shape_index == 0);

	const fork_topology_t topology =
		build_fork_topology(is_balanced, branching, k_fork_nodes_per_thread * num_threads);

	// One queue per thread; shared_queue_t ignores num_queues and keeps one queue.
	const uint32_t num_queues = num_threads;

	worker_team_t team(num_threads);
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

	QueueT queue(num_threads, num_queues);

	std::atomic<bool> done{ false };
	std::atomic<bool> timed_out{ false };

	std::vector<uint64_t> ops_by_thread(num_threads, 0);
	// One publish-group histogram per thread to compare publish batch sizes against joblet.
	std::vector<publish_group_histogram_t> publish_groups(num_threads);

	uint64_t previous_total_ops = 0;
	double best_traversal_seconds = std::numeric_limits<double>::max();

	for (auto _ : state)
	{
		done.store(false, std::memory_order_relaxed);
		timed_out.store(false, std::memory_order_relaxed);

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
				queue_scheduler_t<QueueT> policy{ queue, thread_index };

				const bench_clock_t::time_point watchdog = team.deadline() + k_traversal_timeout;

				if (thread_index == 0)
					policy.publish(nodes[0], joblet_priority_t::normal);

				run_fork_join_traversal(policy, nodes.get(), weight, done, timed_out,
					publish_groups[thread_index], watchdog, ops_by_thread[thread_index]);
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
	state.counters["topology_cv"] = topology.root_subtree_cv;
	state.counters["thread_cv"] = coefficient_of_variation(ops_by_thread.data(), num_threads);

	publish_group_histogram_t merged_groups;
	for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
		merged_groups.merge(publish_groups[thread_index]);

	merged_groups.report(state);

	report_barrier_parks(state, team);
	accumulator.report(state);
}

template<typename QueueT>
static void register_tbb_q_fork_join_sweep(benchmark::internal::Benchmark* bench)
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

					bench->Args({ num_threads, shape_index, branching, weight });
				}
			}
		}
	}

	bench->ArgNames({ "threads", "shape", "branching", "weight" });
	bench->UseManualTime();
}

BENCHMARK(bm_tbb_q_fork_join<shared_queue_t>)->Apply(register_tbb_q_fork_join_sweep<shared_queue_t>)->Name("bm_tbb_q_fork_join/queues:shared");
BENCHMARK(bm_tbb_q_fork_join<per_thread_queue_t>)->Apply(register_tbb_q_fork_join_sweep<per_thread_queue_t>)->Name("bm_tbb_q_fork_join/queues:per_thread");
BENCHMARK(bm_tbb_q_fork_join<per_priority_queue_t>)->Apply(register_tbb_q_fork_join_sweep<per_priority_queue_t>)->Name("bm_tbb_q_fork_join/queues:per_priority");
BENCHMARK(bm_tbb_q_fork_join<masked_priority_queue_t>)->Apply(register_tbb_q_fork_join_sweep<masked_priority_queue_t>)->Name("bm_tbb_q_fork_join/queues:masked");

//////////////////////////////////////////////////////////////////////////

// Measures bm_task_graph_overflow and bm_task_graph_wide on the four queue policies.
//
// Mixes 1 and 2 exercise multiple live priorities. Because queues are unbounded and never spill,
// the subtrees parameter is unused here and exists only so comparison tables align with joblet.
template<typename QueueT>
static void run_tbb_q_graph_overflow_benchmark(benchmark::State& state, uint32_t num_threads,
	uint32_t mix_index, const dag_shape_t& shape)
{
	const priority_mix_t& mix = k_priority_mixes[mix_index];

	const dag_topology_t topology = build_dag_topology(shape);

	worker_team_t team(num_threads);
	bench_accumulator_t accumulator;

	std::unique_ptr<dag_joblet_t[]> nodes(new dag_joblet_t[topology.num_nodes]);

	for (uint32_t index = 0; index < topology.num_nodes; ++index)
	{
		nodes[index].first_dependent = topology.first_dependent[index];
		nodes[index].num_dependents = topology.num_dependents[index];
	}

	QueueT queue(num_threads, num_threads);

	std::atomic<bool> done{ false };
	std::atomic<bool> timed_out{ false };
	std::vector<uint64_t> ops_by_thread(num_threads, 0);
	std::vector<uint64_t> missed_by_thread(num_threads, 0);
	// One publish-group histogram per thread to compare publish batch sizes against joblet.
	std::vector<publish_group_histogram_t> publish_groups(num_threads);

	uint64_t previous_total_ops = 0;
	double best_traversal_seconds = std::numeric_limits<double>::max();

	for (auto _ : state)
	{
		done.store(false, std::memory_order_relaxed);
		timed_out.store(false, std::memory_order_relaxed);

		// Reset in-degrees and deterministic per-node priorities outside the timer.
		team.run([&](uint32_t thread_index)
			{
				for_each_reset_node(topology, thread_index, num_threads, [&](uint32_t index)
					{
						nodes[index].num_pending_deps.store(topology.in_degree[index], std::memory_order_relaxed);
						nodes[index].priority = node_priority(mix, index);
					});
			});

		const double seconds = team.run([&](uint32_t thread_index)
			{
				queue_scheduler_t<QueueT> policy{ queue, thread_index };

				const bench_clock_t::time_point watchdog = team.deadline() + k_traversal_timeout;

				for (uint32_t index = thread_index; index < topology.num_sources; index += num_threads)
					policy.publish(nodes[index], nodes[index].priority);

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
	state.counters["thread_cv"] = coefficient_of_variation(ops_by_thread.data(), num_threads);

	publish_group_histogram_t merged_groups;
	for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
		merged_groups.merge(publish_groups[thread_index]);

	merged_groups.report(state);

	report_barrier_parks(state, team);
	accumulator.report(state);
}

template<typename QueueT>
static void bm_tbb_q_graph_overflow(benchmark::State& state)
{
	run_tbb_q_graph_overflow_benchmark<QueueT>(state,
		uint32_t(state.range(0)),
		uint32_t(state.range(2)),
		k_wide_dag_shape);
}

template<typename QueueT>
static void bm_tbb_q_graph_wide(benchmark::State& state)
{
	run_tbb_q_graph_overflow_benchmark<QueueT>(state,
		uint32_t(state.range(0)),
		uint32_t(state.range(2)),
		k_wide_dag_shapes[uint32_t(state.range(3))]);
}

template<typename QueueT>
static void register_tbb_q_graph_overflow_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	for (int64_t num_threads : { max_threads / 2, max_threads })
	{
		if (num_threads < 1)
			continue;

		for (int64_t mix_index = 0; mix_index < int64_t(k_num_priority_mixes); ++mix_index)
		{
			// Match bm_task_graph_overflow sweep keys so comparison columns align.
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

template<typename QueueT>
static void register_tbb_q_graph_wide_sweep(benchmark::internal::Benchmark* bench)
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

BENCHMARK(bm_tbb_q_graph_overflow<shared_queue_t>)->Apply(register_tbb_q_graph_overflow_sweep<shared_queue_t>)->Name("bm_tbb_q_graph_overflow/queues:shared");
BENCHMARK(bm_tbb_q_graph_overflow<per_thread_queue_t>)->Apply(register_tbb_q_graph_overflow_sweep<per_thread_queue_t>)->Name("bm_tbb_q_graph_overflow/queues:per_thread");
BENCHMARK(bm_tbb_q_graph_overflow<per_priority_queue_t>)->Apply(register_tbb_q_graph_overflow_sweep<per_priority_queue_t>)->Name("bm_tbb_q_graph_overflow/queues:per_priority");
BENCHMARK(bm_tbb_q_graph_overflow<masked_priority_queue_t>)->Apply(register_tbb_q_graph_overflow_sweep<masked_priority_queue_t>)->Name("bm_tbb_q_graph_overflow/queues:masked");

BENCHMARK(bm_tbb_q_graph_wide<shared_queue_t>)->Apply(register_tbb_q_graph_wide_sweep<shared_queue_t>)->Name("bm_tbb_q_graph_wide/queues:shared");
BENCHMARK(bm_tbb_q_graph_wide<per_thread_queue_t>)->Apply(register_tbb_q_graph_wide_sweep<per_thread_queue_t>)->Name("bm_tbb_q_graph_wide/queues:per_thread");
BENCHMARK(bm_tbb_q_graph_wide<per_priority_queue_t>)->Apply(register_tbb_q_graph_wide_sweep<per_priority_queue_t>)->Name("bm_tbb_q_graph_wide/queues:per_priority");
BENCHMARK(bm_tbb_q_graph_wide<masked_priority_queue_t>)->Apply(register_tbb_q_graph_wide_sweep<masked_priority_queue_t>)->Name("bm_tbb_q_graph_wide/queues:masked");

#endif	// JOBLET_BENCH_COMPARE_TBB
