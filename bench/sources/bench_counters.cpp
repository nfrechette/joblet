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

// Compiles out without -counters so ordinary builds do not carry benchmarks that require
// platform-specific counter setup (root and private frameworks on macOS).
#if defined(JOBLET_BENCH_COUNTERS)

#include "bench_utils.h"
#include "bench_counters.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

// Conditional include for the queue arms of bm_counters_cold_steal and bm_counters_graph_shape.
#if defined(JOBLET_BENCH_COMPARE_TBB)
	#include "bench_tbb_utils.h"
#endif

// Unconditional include: bench_graph_workload.h names no TBB types or platform headers.
#include "bench_graph_workload.h"

using namespace joblet;

// Watchdog timeout for graph traversals, equal to bench_task_graph.cpp's k_traversal_timeout.
static constexpr std::chrono::seconds k_graph_traversal_timeout{ 30 };

// Repetitions per point for bm_counters_graph_shape; see register_counter_graph_sweep.
static constexpr int k_graph_shape_repetitions = 5;
using namespace joblet_bench;

// One leaf (64 joblets) per thread, same as the scale rows, so tree traffic stays minimal and
// does not mask cache-line contention on context lines.
static constexpr uint32_t k_working_set_per_thread = 64;

// Priority sweep range for bm_counters_drain, equal to bm_remove_hit.
static constexpr int64_t k_first_priority = 0;
static constexpr int64_t k_last_priority = int64_t(k_num_priorities) - 1;

namespace
{
	//////////////////////////////////////////////////////////////////////////
	// Shared scaffolding
	//
	// Every resident counter row brackets one worker window, sums per-thread deltas, and reports
	// per-operation totals.

	// Process-wide counter session, initialized once. Selected at runtime via
	// JOBLET_BENCH_COUNTER_SET so every event set measures the exact same binary:
	//
	//     sudo ./build/bin/joblet_bench --benchmark_filter=...                  # default
	//     sudo JOBLET_BENCH_COUNTER_SET=mispredict ./build/bin/joblet_bench ... # mispredict
	//     sudo JOBLET_BENCH_COUNTER_SET=contention ./build/bin/joblet_bench ... # contention
	//     sudo JOBLET_BENCH_COUNTER_SET=stall ./build/bin/joblet_bench ...      # stall
	//
	// Unknown values fall back to the default set; output columns always name the active events.
	counter_session_t& counters()
	{
		struct event_set_t
		{
			const char* const* names;
			uint32_t count;
		};

		static const event_set_t set = []() -> event_set_t
			{
				const char* requested = std::getenv("JOBLET_BENCH_COUNTER_SET");

				if (requested != nullptr && std::strcmp(requested, "mispredict") == 0)
					return { k_mispredict_counter_events, k_num_mispredict_counter_events };

				if (requested != nullptr && std::strcmp(requested, "stall") == 0)
					return { k_stall_counter_events, k_num_stall_counter_events };

				if (requested != nullptr && std::strcmp(requested, "contention") == 0)
					return { k_contention_counter_events, k_num_contention_counter_events };

				return { k_default_counter_events, k_num_default_counter_events };
			}();

		static counter_session_t session(set.names, set.count);

		return session;
	}

	// Skips the benchmark cleanly when counters are unavailable instead of report zeroes.
	bool counters_ready(benchmark::State& state)
	{
		if (counters().is_available()) [[likely]]
			return true;

		state.SkipWithError(counters().error());
		return false;
	}

	// Seeds per-thread RNG states once across windows with the same constants as bench_priority.cpp.
	void seed_random_states(std::vector<padded_random_state_t>& random_states)
	{
		for (uint32_t thread_index = 0; thread_index < random_states.size(); ++thread_index)
			random_states[thread_index].value = 0x9e3779b9u + (thread_index * 0x85ebca6bu);
	}

	// Accumulates per-thread counter deltas and operation counts across iterations, then reports
	// totals per operation.
	class counted_sweep_t
	{
	public:
		explicit counted_sweep_t(uint32_t num_threads)
			: m_counters_by_thread(num_threads)
			, m_ops_by_thread(num_threads, 0)
			, m_num_threads(num_threads)
		{
		}

		counted_sweep_t(const counted_sweep_t&) = delete;
		counted_sweep_t& operator=(const counted_sweep_t&) = delete;

		// Returns completed operations or k_starved; writes counter deltas into counters_out.
		using window_fn_t = std::function<uint64_t(uint32_t thread_index, counter_values_t& counters_out)>;

		void run(benchmark::State& state, worker_team_t& team, const window_fn_t& window)
		{
			for (auto _ : state)
			{
				const double seconds = team.run([&](uint32_t thread_index)
					{
						counter_values_t deltas;
						const uint64_t num_ops = window(thread_index, deltas);

						if (num_ops == k_starved) [[unlikely]]
						{
							// Clear the slot so a starved round cannot reuse the previous round's delta.
							m_starved.store(true, std::memory_order_relaxed);
							m_counters_by_thread[thread_index] = counter_values_t();
						}
						else
						{
							m_ops_by_thread[thread_index] += num_ops;
							m_counters_by_thread[thread_index] = deltas;
						}
					});

				for (uint32_t thread_index = 0; thread_index < m_num_threads; ++thread_index)
				{
					for (uint32_t event_index = 0; event_index < counters().num_events(); ++event_index)
						m_totals.values[event_index] += m_counters_by_thread[thread_index].values[event_index];
				}

				uint64_t round_ops = 0;
				for (uint32_t thread_index = 0; thread_index < m_num_threads; ++thread_index)
					round_ops += m_ops_by_thread[thread_index];

				state.SetIterationTime(seconds);
				m_total_ops = round_ops;
			}
		}

		bool starved() const { return m_starved.load(std::memory_order_relaxed); }

		// Total operations across all threads and iterations (denominator for extra per-op counters).
		uint64_t total_ops() const { return m_total_ops; }

		// Sums deltas across threads before division so every operation has equal weight.
		void report(benchmark::State& state) const
		{
			if (m_total_ops == 0)
				return;

			for (uint32_t event_index = 0; event_index < counters().num_events(); ++event_index)
				state.counters[counters().event_name(event_index)] = double(m_totals.values[event_index]) / double(m_total_ops);
		}

	private:
		std::vector<counter_values_t> m_counters_by_thread;
		std::vector<uint64_t> m_ops_by_thread;
		counter_values_t m_totals;
		std::atomic<bool> m_starved{ false };
		uint64_t m_total_ops = 0;
		uint32_t m_num_threads = 0;
	};

	// Tracks failed removal attempts on mixed-priority rows. Compare retries_per_op against
	// INST_ALL to separate retry convoys from extra work per attempt.
	struct retry_tally_t
	{
		explicit retry_tally_t(uint32_t num_threads)
			: failed_by_thread(num_threads, 0)
			, max_retries_by_thread(num_threads, 0)
		{
		}

		void report(benchmark::State& state, uint64_t total_ops) const
		{
			if (total_ops == 0)
				return;

			uint64_t total_failed = 0;
			for (uint64_t failed : failed_by_thread)
				total_failed += failed;

			uint32_t max_retries = 0;
			for (uint32_t retries : max_retries_by_thread)
				max_retries = std::max(max_retries, retries);

			state.counters["retries_per_op"] = double(total_failed) / double(total_ops);
			state.counters["max_retries"] = double(max_retries);
		}

		std::vector<uint64_t> failed_by_thread;
		std::vector<uint32_t> max_retries_by_thread;
	};

	//////////////////////////////////////////////////////////////////////////
	// The windows

	// Matches bench_scaling.cpp's run_window. Counters bracket the whole window because a counter
	// read is a syscall and costs far more than one ~23ns operation.
	uint64_t run_counted_window(thread_context_t& context, const worker_team_t& team,
		counter_values_t& counters_out)
	{
		tree_t& tree = *team.tree();

		const bench_clock_t::time_point deadline = team.deadline();
		uint64_t num_ops = 0;

		const counter_values_t before = counters().read();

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

				to_bench_joblet<bench_joblet_t>(joblet)->dispatch();

				tree.add(context, *joblet, uint32_t(joblet_priority_t::normal));
				++num_ops;
			}
		} while (bench_clock_t::now() < deadline);

		counters_out = counters().read() - before;
		return num_ops;
	}

	// Matches bench_priority.cpp's run_mixed_window with counters around the window so results align
	// with bm_priority_mix. Takes tree explicitly because the isolated arm uses one tree per worker.
	uint64_t run_counted_mixed_window(thread_context_t& context, tree_t& tree,
		const worker_team_t& team, const priority_mix_t& mix, uint32_t& random_state,
		counter_values_t& counters_out, uint64_t& out_failed_attempts, uint32_t& out_max_retries)
	{
		const bench_clock_t::time_point deadline = team.deadline();
		uint64_t num_ops = 0;
		uint64_t failed_attempts = 0;

		// Keep per-thread tallies in locals until window end so adjacent array entries do not cause
		// cache line contention inside the counter read.
		uint32_t max_retries = 0;

		const counter_values_t before = counters().read();

		do
		{
			for (uint32_t op_index = 0; op_index < k_ops_per_deadline_check; ++op_index)
			{
				joblet_t* joblet = nullptr;
				uint32_t attempt = 0;

				for (; joblet == nullptr; ++attempt)
				{
					if (attempt >= k_mixed_starvation_attempts) [[unlikely]]
						return k_starved;

					joblet = tree.try_remove(context);
				}

				max_retries = std::max(max_retries, attempt - 1);
				failed_attempts += attempt - 1;

				to_bench_joblet<bench_joblet_t>(joblet)->dispatch();

				// Draw a fresh priority per add (same as run_mixed_window).
				tree.add(context, *joblet, uint32_t(draw_priority(mix, random_state)));
				++num_ops;
			}
		} while (bench_clock_t::now() < deadline);

		counters_out = counters().read() - before;
		out_failed_attempts += failed_attempts;
		out_max_retries = std::max(out_max_retries, max_retries);

		return num_ops;
	}

	//////////////////////////////////////////////////////////////////////////
	// Joblet for bm_counters_priority_locality that records which thread last added it.
	//
	// Valid only when every add stays local to its thread's subtree (enforced by check_fast_path at
	// 64 joblets per thread). Fits in bench_joblet_t's unused tail bytes at offset 16 so the type
	// stays one cache line (256 bytes) and adds no extra cache-line touch.
	struct locality_joblet_t : bench_joblet_t
	{
		uint32_t last_adder = ~uint32_t(0);
	};

	// Mirrors bm_remove_hit: drains a subtree that this same thread filled, with no interleaved adds.
	// Counters bracket only the fixed-count drain, not the refill or a final empty miss.
	uint64_t run_counted_drain_window(thread_context_t& context, const worker_team_t& team,
		compact_joblet_t* joblets, joblet_priority_t priority, counter_values_t& counters_out)
	{
		tree_t& tree = *team.tree();

		const bench_clock_t::time_point deadline = team.deadline();
		uint64_t num_ops = 0;

		counter_values_t totals;

		do
		{
			// Refill stays outside the counters. One thread owns the tree, so every item returns.
			for (uint32_t index = 0; index < k_batch_size; ++index)
				tree.add(context, joblets[index], uint32_t(priority));

			const counter_values_t before = counters().read();

			for (uint32_t index = 0; index < k_batch_size; ++index)
			{
				joblet_t* joblet = nullptr;

				for (uint32_t attempt = 0; joblet == nullptr; ++attempt)
				{
					if (attempt >= k_max_starvation_attempts) [[unlikely]]
						return k_starved;

					joblet = tree.try_remove(context);
				}
			}

			const counter_values_t deltas = counters().read() - before;

			for (uint32_t event_index = 0; event_index < k_max_counter_events; ++event_index)
				totals.values[event_index] += deltas.values[event_index];

			num_ops += k_batch_size;
		} while (bench_clock_t::now() < deadline);

		counters_out = totals;
		return num_ops;
	}

	// Mirrors bm_add: adds a batch into an empty subtree. Counters bracket only the adds, not the
	// drain that resets the tree for the next batch.
	uint64_t run_counted_add_window(thread_context_t& context, const worker_team_t& team,
		compact_joblet_t* joblets, counter_values_t& counters_out)
	{
		tree_t& tree = *team.tree();

		const bench_clock_t::time_point deadline = team.deadline();
		uint64_t num_ops = 0;

		counter_values_t totals;

		do
		{
			const counter_values_t before = counters().read();

			for (uint32_t index = 0; index < k_batch_size; ++index)
				tree.add(context, joblets[index], uint32_t(joblet_priority_t::normal));

			const counter_values_t deltas = counters().read() - before;

			for (uint32_t event_index = 0; event_index < k_max_counter_events; ++event_index)
				totals.values[event_index] += deltas.values[event_index];

			num_ops += k_batch_size;

			// Drain stays outside the counters. One thread owns the tree, so every item returns.
			for (uint32_t index = 0; index < k_batch_size; ++index)
			{
				joblet_t* joblet = nullptr;

				for (uint32_t attempt = 0; joblet == nullptr; ++attempt)
				{
					if (attempt >= k_max_starvation_attempts) [[unlikely]]
						return k_starved;

					joblet = tree.try_remove(context);
				}
			}
		} while (bench_clock_t::now() < deadline);

		counters_out = totals;

		return num_ops;
	}

	// Mirrors bm_add_batch: sweeps run length for batch adds into an empty subtree. Counters bracket
	// only the batch adds to separate instruction count from L1D store misses at the ~2ns plateau.
	uint64_t run_counted_add_batch_window(thread_context_t& context, const worker_team_t& team,
		joblet_t* const* pointers, uint32_t num_joblets_per_run, counter_values_t& counters_out)
	{
		tree_t& tree = *team.tree();

		const bench_clock_t::time_point deadline = team.deadline();
		uint64_t num_ops = 0;

		counter_values_t totals;

		do
		{
			const counter_values_t before = counters().read();

			for (uint32_t index = 0; index < k_batch_size; index += num_joblets_per_run)
				tree.add(context, pointers + index, num_joblets_per_run, uint32_t(joblet_priority_t::normal));

			const counter_values_t deltas = counters().read() - before;

			for (uint32_t event_index = 0; event_index < k_max_counter_events; ++event_index)
				totals.values[event_index] += deltas.values[event_index];

			// Divide by joblet count (not run count) to match bm_add_batch and bm_counters_add.
			num_ops += k_batch_size;

			// Drain stays outside the counters. One thread owns the tree, so every item returns.
			for (uint32_t index = 0; index < k_batch_size; ++index)
			{
				joblet_t* joblet = nullptr;

				for (uint32_t attempt = 0; joblet == nullptr; ++attempt)
				{
					if (attempt >= k_max_starvation_attempts) [[unlikely]]
						return k_starved;

					joblet = tree.try_remove(context);
				}
			}
		} while (bench_clock_t::now() < deadline);

		counters_out = totals;

		return num_ops;
	}

	// Variant of run_counted_mixed_window that counts remote removals. Kept separate so the extra
	// load and branch do not affect bm_counters_priority_mix.
	uint64_t run_locality_window(thread_context_t& context, const worker_team_t& team,
		const priority_mix_t& mix, uint32_t thread_index, uint32_t& random_state,
		counter_values_t& counters_out, uint64_t& out_remote_removals)
	{
		tree_t& tree = *team.tree();

		const bench_clock_t::time_point deadline = team.deadline();
		uint64_t num_ops = 0;

		// Keep total in a local until window end to avoid cache line contention.
		uint64_t remote_removals = 0;

		const counter_values_t before = counters().read();

		do
		{
			for (uint32_t op_index = 0; op_index < k_ops_per_deadline_check; ++op_index)
			{
				joblet_t* joblet = nullptr;

				for (uint32_t attempt = 0; joblet == nullptr; ++attempt)
				{
					if (attempt >= k_mixed_starvation_attempts) [[unlikely]]
						return k_starved;

					joblet = tree.try_remove(context);
				}

				locality_joblet_t* bench_joblet = static_cast<locality_joblet_t*>(joblet);

				if (bench_joblet->last_adder != thread_index)
					++remote_removals;

				bench_joblet->dispatch();

				// Stamp before tree.add so the add's release orders last_adder before any consumer
				// reads it after try_remove.
				bench_joblet->last_adder = thread_index;

				tree.add(context, *joblet, uint32_t(draw_priority(mix, random_state)));
				++num_ops;
			}
		} while (bench_clock_t::now() < deadline);

		counters_out = counters().read() - before;
		out_remote_removals += remote_removals;

		return num_ops;
	}
}

//////////////////////////////////////////////////////////////////////////

// Counter arm of bm_scaling_local: measures per-op counters for the resident remove-dispatch-add
// loop across thread counts. Store misses verify context-line isolation.
static void bm_counters_local(benchmark::State& state)
{
	const uint32_t num_threads = uint32_t(state.range(0));

	if (!counters_ready(state))
		return;

	tree_t tree(num_threads);

	worker_team_t team(num_threads, &tree);
	joblet_pool_t<bench_joblet_t> pool(num_threads, k_working_set_per_thread);

	team.run([&](uint32_t thread_index)
		{
			thread_context_t& context = team.context(thread_index);
			bench_joblet_t* joblets = pool.thread_slice(thread_index);

			for (uint32_t index = 0; index < k_working_set_per_thread; ++index)
				tree.add(context, joblets[index], uint32_t(joblet_priority_t::normal));
		});

	counted_sweep_t sweep(num_threads);

	sweep.run(state, team, [&](uint32_t thread_index, counter_values_t& deltas)
		{
			return run_counted_window(team.context(thread_index), team, deltas);
		});

	if (sweep.starved())
		state.SkipWithError("A thread starved, the working set is too small for this thread count");

	sweep.report(state);

	check_fast_path(state, team);
	drain_tree(state, team);

	report_barrier_parks(state, team);
}

static void register_counter_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	for (int64_t num_threads = 1; num_threads <= max_threads; ++num_threads)
		bench->Args({ num_threads });

	bench->ArgNames({ "threads" });
	bench->UseManualTime();
}

BENCHMARK(bm_counters_local)->Apply(register_counter_sweep);

//////////////////////////////////////////////////////////////////////////

// Counter arm of bm_scaling_aliased (fewer subtrees than threads). Reveals cache-line traffic
// between release-cache arms under default and contention event sets (see TODO.md).
static void bm_counters_aliased(benchmark::State& state)
{
	const uint32_t num_subtrees = uint32_t(state.range(0));
	const uint32_t working_set = uint32_t(state.range(2));
	const uint32_t num_threads = num_performance_cores();

	if (!counters_ready(state))
		return;

	tree_t tree(num_subtrees);

	// Round-robin wrap maps worker thread_index to subtree thread_index % num_subtrees.
	worker_team_t team(num_threads, &tree);
	joblet_pool_t<bench_joblet_t> pool(num_threads, working_set);

	team.run([&](uint32_t thread_index)
		{
			thread_context_t& context = team.context(thread_index);
			bench_joblet_t* joblets = pool.thread_slice(thread_index);

			for (uint32_t index = 0; index < working_set; ++index)
				tree.add(context, joblets[index], uint32_t(joblet_priority_t::normal));
		});

	check_fast_path(state, team);

	counted_sweep_t sweep(num_threads);

	sweep.run(state, team, [&](uint32_t thread_index, counter_values_t& deltas)
		{
			return run_counted_window(team.context(thread_index), team, deltas);
		});

	if (sweep.starved())
		state.SkipWithError("A thread starved, the working set is too small for this thread count");

	sweep.report(state);

	check_fast_path(state, team);
	drain_tree(state, team);

	report_barrier_parks(state, team);
}

BENCHMARK(bm_counters_aliased)->Apply([](benchmark::internal::Benchmark* bench)
	{
		register_aliasing_sweep(bench, "subtrees");
	});

//////////////////////////////////////////////////////////////////////////

// Counter arm of bm_add: measures isolated batch adds on one thread with no interleaved removals.
static void bm_counters_add(benchmark::State& state)
{
	if (!counters_ready(state))
		return;

	tree_t tree(1);

	worker_team_t team(1, &tree);
	joblet_pool_t<compact_joblet_t> pool(1, k_batch_size);

	counted_sweep_t sweep(1);

	sweep.run(state, team, [&](uint32_t thread_index, counter_values_t& deltas)
		{
			return run_counted_add_window(team.context(thread_index), team, pool.thread_slice(thread_index), deltas);
		});

	if (sweep.starved())
		state.SkipWithError("A removal came up empty on a tree only this thread adds to");

	sweep.report(state);

	check_fast_path(state, team);
	drain_tree(state, team);

	report_barrier_parks(state, team);
}

BENCHMARK(bm_counters_add)->UseManualTime();

//////////////////////////////////////////////////////////////////////////

// Counter arm of bm_remove_hit: measures isolated drains on one thread, swept across priorities.
static void bm_counters_drain(benchmark::State& state)
{
	const joblet_priority_t priority = joblet_priority_t(uint32_t(state.range(0)));

	if (!counters_ready(state))
		return;

	tree_t tree(1);

	worker_team_t team(1, &tree);
	joblet_pool_t<compact_joblet_t> pool(1, k_batch_size);

	counted_sweep_t sweep(1);

	sweep.run(state, team, [&](uint32_t thread_index, counter_values_t& deltas)
		{
			return run_counted_drain_window(team.context(thread_index), team,
				pool.thread_slice(thread_index), priority, deltas);
		});

	if (sweep.starved())
		state.SkipWithError("A removal came up empty on a tree only this thread adds to");

	sweep.report(state);

	check_fast_path(state, team);
	drain_tree(state, team);

	report_barrier_parks(state, team);
}

BENCHMARK(bm_counters_drain)
	->UseManualTime()
	->ArgName("priority")
	->DenseRange(k_first_priority, k_last_priority);

//////////////////////////////////////////////////////////////////////////

// Counter arm of bm_add_batch: measures batch adds on one thread across run lengths 1 to 256.
// Compare against bm_counters_add to see per-joblet instruction savings of the batch API.
static void bm_counters_add_batch(benchmark::State& state)
{
	if (!counters_ready(state))
		return;

	const uint32_t num_joblets_per_run = uint32_t(state.range(0));

	tree_t tree(1);

	worker_team_t team(1, &tree);
	joblet_pool_t<compact_joblet_t> pool(1, k_batch_size);

	// Built once outside the window and read inside it, as in bm_add_batch: pointer loads are part
	// of the batch API cost.
	std::vector<joblet_t*> pointers(k_batch_size);

	{
		compact_joblet_t* joblets = pool.thread_slice(0);

		for (uint32_t index = 0; index < k_batch_size; ++index)
			pointers[index] = &joblets[index];
	}

	counted_sweep_t sweep(1);

	sweep.run(state, team, [&](uint32_t thread_index, counter_values_t& deltas)
		{
			return run_counted_add_batch_window(team.context(thread_index), team, pointers.data(), num_joblets_per_run, deltas);
		});

	if (sweep.starved())
		state.SkipWithError("A removal came up empty on a tree only this thread adds to");

	sweep.report(state);

	check_fast_path(state, team);
	drain_tree(state, team);

	report_barrier_parks(state, team);
}

// Every run length divides k_batch_size so every column adds the exact same joblet count.
BENCHMARK(bm_counters_add_batch)
	->UseManualTime()
	->ArgName("run")
	->RangeMultiplier(2)
	->Range(1, 256);

//////////////////////////////////////////////////////////////////////////

// Counter arm of bm_add_evict_contended: measures concurrent overflow adds on a full tree.
//
// Under the contention event set, ATOMIC_OR_EXCLUSIVE_SUCC reads 2.000 per add (claim and push cas
// on spill), and failed cas attempts appear in ATOMIC_OR_EXCLUSIVE_FAIL. Uses its own loop because
// each iteration requires untimed fill and drain rounds around the counted adds.
static void bm_counters_add_overflow(benchmark::State& state)
{
	const uint32_t num_threads = uint32_t(state.range(0));
	const contended_overflow_layout_t layout = make_contended_overflow_layout(num_threads, evict_outcome_t(state.range(1)));
	const uint32_t num_unowned_subtrees = layout.num_unowned_subtrees;
	const uint32_t num_subtrees = num_threads + num_unowned_subtrees;

	if (!counters_ready(state))
		return;

	if (num_subtrees > tree_t::k_max_subtrees)
	{
		state.SkipWithError("More subtrees than the root mask holds");
		return;
	}

	tree_t tree(num_subtrees);

	worker_team_t team(num_threads, &tree);

	// Line-wide joblets so displaced items on the spill list share no cache line across threads.
	joblet_pool_t<bench_joblet_t> pool(num_subtrees, k_num_joblets_per_subtree + k_contended_batch_size);

	// Bind unowned contexts to the extra subtrees past num_threads, as in bm_add_evict_contended.
	std::vector<thread_context_t> unowned_contexts(num_unowned_subtrees);
	for (uint32_t index = 0; index < num_unowned_subtrees; ++index)
	{
		if (!unowned_contexts[index].initialize(tree, num_threads + index))
		{
			state.SkipWithError("Could not seat the unowned subtrees");
			return;
		}
	}

	std::vector<counter_values_t> counters_by_thread(num_threads);
	counter_values_t totals;
	uint64_t total_ops = 0;

	for (auto _ : state)
	{
		// Flush and fill all subtrees to capacity before the counted overflow round.
		for (uint32_t index = 0; index < num_unowned_subtrees; ++index)
		{
			unowned_contexts[index].flush();

			bench_joblet_t* joblets = pool.thread_slice(num_threads + index);
			for (uint32_t joblet_index = 0; joblet_index < k_num_joblets_per_subtree; ++joblet_index)
				tree.add(unowned_contexts[index], joblets[joblet_index], uint32_t(joblet_priority_t::low));
		}

		team.run([&](uint32_t thread_index)
			{
				thread_context_t& context = team.context(thread_index);
				bench_joblet_t* joblets = pool.thread_slice(thread_index);

				context.flush();

				for (uint32_t index = 0; index < k_num_joblets_per_subtree; ++index)
					tree.add(context, joblets[index], uint32_t(layout.resident_priority));
			});

		// Counters bracket only the overflow adds on each worker thread.
		const double seconds = team.run([&](uint32_t thread_index)
			{
				thread_context_t& context = team.context(thread_index);
				bench_joblet_t* joblets = pool.thread_slice(thread_index) + k_num_joblets_per_subtree;

				const counter_values_t before = counters().read();

				for (uint32_t index = 0; index < k_contended_batch_size; ++index)
					tree.add(context, joblets[index], uint32_t(layout.added_priority));

				counters_by_thread[thread_index] = counters().read() - before;
			});

		// Verify every add overflowed onto a spill list and never fell back to a normal add.
		const uint32_t num_expected_spills = num_threads * k_contended_batch_size;
		const tree_stats_t stats = team.last_round_stats();

		if (stats.num_spilled_joblets != num_expected_spills || stats.num_free_entries != 0)
		{
			state.SkipWithError("The tree was not full for every add");
			break;
		}

		for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
		{
			for (uint32_t event_index = 0; event_index < counters().num_events(); ++event_index)
				totals.values[event_index] += counters_by_thread[thread_index].values[event_index];
		}

		total_ops += num_expected_spills;

		state.SetIterationTime(seconds);

		drain_tree(state, team);
	}

	// Sum across threads and divide by total adds, same as counted_sweep_t::report.
	if (total_ops != 0)
	{
		for (uint32_t event_index = 0; event_index < counters().num_events(); ++event_index)
			state.counters[counters().event_name(event_index)] = double(totals.values[event_index]) / double(total_ops);
	}

	report_barrier_parks(state, team);
}

BENCHMARK(bm_counters_add_overflow)->Apply(register_contended_sweep);

//////////////////////////////////////////////////////////////////////////

// Counter arm of bm_remove_steal: measures one consumer that drains a remote producer's subtree.
//
// Exercises the try_remove_from_subtree -> try_remove_from_root handoff that local rows never hit.
// Keeps its own accumulation loop so the producer refill stays outside the clock and counters.
static void bm_counters_steal(benchmark::State& state)
{
	static constexpr uint32_t k_producer_thread = 0;
	static constexpr uint32_t k_consumer_thread = 1;

	if (!counters_ready(state))
		return;

	tree_t tree(2);

	worker_team_t team(2, &tree);
	joblet_pool_t<bench_joblet_t> pool(2, k_batch_size);

	counter_values_t totals;
	uint64_t total_ops = 0;

	for (auto _ : state)
	{
		team.run([&](uint32_t thread_index)
			{
				if (thread_index != k_producer_thread)
					return;

				thread_context_t& context = team.context(thread_index);
				bench_joblet_t* joblets = pool.thread_slice(thread_index);

				for (uint32_t index = 0; index < k_batch_size; ++index)
					tree.add(context, joblets[index], uint32_t(joblet_priority_t::normal));
			});

		check_fast_path(state, team);

		double seconds = 0.0;
		uint64_t num_removed = 0;
		counter_values_t deltas;

		team.run([&](uint32_t thread_index)
			{
				if (thread_index != k_consumer_thread)
					return;

				thread_context_t& context = team.context(thread_index);

				const bench_clock_t::time_point start = bench_clock_t::now();
				const counter_values_t before = counters().read();

				uint64_t count = 0;
				while (tree.try_remove(context) != nullptr)
					++count;

				deltas = counters().read() - before;
				const bench_clock_t::time_point end = bench_clock_t::now();

				seconds = elapsed_seconds(start, end);
				num_removed = count;
			});

		for (uint32_t event_index = 0; event_index < counters().num_events(); ++event_index)
			totals.values[event_index] += deltas.values[event_index];

		total_ops += num_removed;

		state.SetIterationTime(seconds);

		drain_tree(state, team);
	}

	// Sum across windows and divide by total removals, same as counted_sweep_t::report.
	if (total_ops != 0)
	{
		for (uint32_t event_index = 0; event_index < counters().num_events(); ++event_index)
			state.counters[counters().event_name(event_index)] = double(totals.values[event_index]) / double(total_ops);
	}
}

BENCHMARK(bm_counters_steal)->UseManualTime();

//////////////////////////////////////////////////////////////////////////

// Counter arm of bm_priority_mix: measures mixed-priority costs across thread counts and mixes.
//
// Separates retry convoys (higher INST_ALL with steady IPC) from root-mask coherence stalls (flat
// INST_ALL with lower IPC and higher retired store misses; see docs/details/work_mask_invariant.md).
// Mix 0 is the all-normal control.
static void bm_counters_priority_mix(benchmark::State& state)
{
	const uint32_t num_threads = uint32_t(state.range(0));
	const uint32_t mix_index = uint32_t(state.range(1));
	const priority_mix_t& mix = k_priority_mixes[mix_index];

	if (!counters_ready(state))
		return;

	tree_t tree(num_threads);

	worker_team_t team(num_threads, &tree);
	joblet_pool_t<bench_joblet_t> pool(num_threads, k_working_set_per_thread);

	std::vector<padded_random_state_t> random_states(num_threads);
	seed_random_states(random_states);

	// Untimed seed from mix so the population starts at target priority shares.
	team.run([&](uint32_t thread_index)
		{
			thread_context_t& context = team.context(thread_index);
			bench_joblet_t* joblets = pool.thread_slice(thread_index);
			uint32_t& random_state = random_states[thread_index].value;

			for (uint32_t index = 0; index < k_working_set_per_thread; ++index)
				tree.add(context, joblets[index], uint32_t(draw_priority(mix, random_state)));
		});

	check_fast_path(state, team);

	counted_sweep_t sweep(num_threads);
	retry_tally_t retries(num_threads);

	sweep.run(state, team, [&](uint32_t thread_index, counter_values_t& deltas)
		{
			return run_counted_mixed_window(team.context(thread_index), tree, team, mix,
				random_states[thread_index].value, deltas,
				retries.failed_by_thread[thread_index], retries.max_retries_by_thread[thread_index]);
		});

	if (sweep.starved())
		state.SkipWithError("A thread starved, even against the raised budget these rows carry");

	sweep.report(state);
	retries.report(state, sweep.total_ops());

	drain_tree(state, team);

	report_barrier_parks(state, team);
}

static void register_counter_mix_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	for (int64_t mix_index = 0; mix_index < int64_t(k_num_priority_mixes); ++mix_index)
	{
		for (int64_t num_threads = 1; num_threads <= max_threads; ++num_threads)
			bench->Args({ num_threads, mix_index });
	}

	bench->ArgNames({ "threads", "mix" });
	bench->UseManualTime();
}

BENCHMARK(bm_counters_priority_mix)->Apply(register_counter_mix_sweep);

//////////////////////////////////////////////////////////////////////////

// Measures remote_frac (share of removals from another thread's subtree) over bm_counters_priority_mix's
// sweep. Separates root-mask line contention from remote subtree descent.
//
// Mix 0 stays at 0 because each thread always finds work in its own subtree. locality_joblet_t
// fits in bench_joblet_t's unused tail bytes, so memory layout matches bm_counters_priority_mix.
static void bm_counters_priority_locality(benchmark::State& state)
{
	const uint32_t num_threads = uint32_t(state.range(0));
	const uint32_t mix_index = uint32_t(state.range(1));
	const priority_mix_t& mix = k_priority_mixes[mix_index];

	if (!counters_ready(state))
		return;

	tree_t tree(num_threads);

	worker_team_t team(num_threads, &tree);
	joblet_pool_t<locality_joblet_t> pool(num_threads, k_working_set_per_thread);

	std::vector<padded_random_state_t> random_states(num_threads);
	seed_random_states(random_states);

	team.run([&](uint32_t thread_index)
		{
			thread_context_t& context = team.context(thread_index);
			locality_joblet_t* joblets = pool.thread_slice(thread_index);
			uint32_t& random_state = random_states[thread_index].value;

			for (uint32_t index = 0; index < k_working_set_per_thread; ++index)
			{
				// Seed last_adder so the first window does not count initial items as remote.
				joblets[index].last_adder = thread_index;
				tree.add(context, joblets[index], uint32_t(draw_priority(mix, random_state)));
			}
		});

	// Assert that adds stayed local so last_adder != thread_index implies a remote removal.
	check_fast_path(state, team);

	counted_sweep_t sweep(num_threads);
	std::vector<uint64_t> remote_by_thread(num_threads, 0);

	sweep.run(state, team, [&](uint32_t thread_index, counter_values_t& deltas)
		{
			return run_locality_window(team.context(thread_index), team, mix, thread_index,
				random_states[thread_index].value, deltas, remote_by_thread[thread_index]);
		});

	if (sweep.starved())
		state.SkipWithError("A thread starved, even against the raised budget these rows carry");

	sweep.report(state);

	if (sweep.total_ops() != 0)
	{
		uint64_t total_remote = 0;
		for (uint64_t remote : remote_by_thread)
			total_remote += remote;

		state.counters["remote_frac"] = double(total_remote) / double(sweep.total_ops());
	}

	drain_tree(state, team);

	report_barrier_parks(state, team);
}

BENCHMARK(bm_counters_priority_locality)->Apply(register_counter_mix_sweep);

//////////////////////////////////////////////////////////////////////////

// Control arm for bm_counters_priority_mix where each worker owns a private single-subtree tree.
// Removes all inter-thread coherence traffic to separate capacity misses from coherence misses.
static void bm_counters_priority_isolated(benchmark::State& state)
{
	const uint32_t num_threads = uint32_t(state.range(0));
	const uint32_t mix_index = uint32_t(state.range(1));
	const priority_mix_t& mix = k_priority_mixes[mix_index];

	if (!counters_ready(state))
		return;

	// Neither tree_t nor thread_context_t is movable. Declare trees before contexts so contexts
	// flush and release entries before their trees destruct.
	std::vector<std::unique_ptr<tree_t>> trees(num_threads);
	std::unique_ptr<thread_context_t[]> contexts(new thread_context_t[num_threads]);

	for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
	{
		// One private subtree per worker so no two threads share any tree state.
		trees[thread_index] = std::make_unique<tree_t>(1);
		contexts[thread_index].initialize(*trees[thread_index]);
	}

	// Null tree: use worker_team_t only for threads and shared deadline.
	worker_team_t team(num_threads, nullptr);
	joblet_pool_t<bench_joblet_t> pool(num_threads, k_working_set_per_thread);

	std::vector<padded_random_state_t> random_states(num_threads);
	seed_random_states(random_states);

	team.run([&](uint32_t thread_index)
		{
			bench_joblet_t* joblets = pool.thread_slice(thread_index);
			uint32_t& random_state = random_states[thread_index].value;

			for (uint32_t index = 0; index < k_working_set_per_thread; ++index)
				trees[thread_index]->add(contexts[thread_index], joblets[index], uint32_t(draw_priority(mix, random_state)));
		});

	counted_sweep_t sweep(num_threads);
	retry_tally_t retries(num_threads);

	sweep.run(state, team, [&](uint32_t thread_index, counter_values_t& deltas)
		{
			return run_counted_mixed_window(contexts[thread_index], *trees[thread_index], team, mix,
				random_states[thread_index].value, deltas,
				retries.failed_by_thread[thread_index], retries.max_retries_by_thread[thread_index]);
		});

	if (sweep.starved())
		state.SkipWithError("A thread starved, even against the raised budget these rows carry");

	sweep.report(state);
	retries.report(state, sweep.total_ops());

	// Each worker drains only its own private tree.
	team.run([&](uint32_t thread_index)
		{
			for (uint32_t index = 0; index < k_working_set_per_thread; ++index)
			{
				if (trees[thread_index]->try_remove(contexts[thread_index]) == nullptr)
					break;
			}
		});

	report_barrier_parks(state, team);
}

static void register_isolated_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	// Include mix 0 as the isolated-tree control.
	for (int64_t mix_index = 0; mix_index < 2; ++mix_index)
	{
		for (int64_t num_threads = 1; num_threads <= max_threads; ++num_threads)
			bench->Args({ num_threads, mix_index });
	}

	bench->ArgNames({ "threads", "mix" });
	bench->UseManualTime();
}

BENCHMARK(bm_counters_priority_isolated)->Apply(register_isolated_sweep);

//////////////////////////////////////////////////////////////////////////

// Sweeps resident joblet count (64, 256, 1024 per thread -> 1, 4, 16 leaves) on the mixed-priority
// workload to test whether store misses scale with cache footprint or stay flat (coherence-bound).
static void bm_counters_priority_footprint(benchmark::State& state)
{
	const uint32_t num_threads = uint32_t(state.range(0));
	const uint32_t mix_index = uint32_t(state.range(1));
	const uint32_t working_set = uint32_t(state.range(2));
	const priority_mix_t& mix = k_priority_mixes[mix_index];

	if (!counters_ready(state))
		return;

	tree_t tree(num_threads);

	worker_team_t team(num_threads, &tree);
	joblet_pool_t<bench_joblet_t> pool(num_threads, working_set);

	std::vector<padded_random_state_t> random_states(num_threads);
	seed_random_states(random_states);

	team.run([&](uint32_t thread_index)
		{
			thread_context_t& context = team.context(thread_index);
			bench_joblet_t* joblets = pool.thread_slice(thread_index);
			uint32_t& random_state = random_states[thread_index].value;

			for (uint32_t index = 0; index < working_set; ++index)
				tree.add(context, joblets[index], uint32_t(draw_priority(mix, random_state)));
		});

	check_fast_path(state, team);

	counted_sweep_t sweep(num_threads);
	retry_tally_t retries(num_threads);

	sweep.run(state, team, [&](uint32_t thread_index, counter_values_t& deltas)
		{
			return run_counted_mixed_window(team.context(thread_index), tree, team, mix,
				random_states[thread_index].value, deltas,
				retries.failed_by_thread[thread_index], retries.max_retries_by_thread[thread_index]);
		});

	if (sweep.starved())
		state.SkipWithError("A thread starved, even against the raised budget these rows carry");

	sweep.report(state);
	retries.report(state, sweep.total_ops());

	drain_tree(state, team);

	report_barrier_parks(state, team);
}

static void register_footprint_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	// Three thread points: 2 (where root-mask traffic starts with near-zero remote descent), 4,
	// and max_threads.
	const int64_t thread_counts[] = { 2, 4, max_threads };

	// 1, 4, and 16 leaves per thread (16x footprint range).
	const int64_t working_sets[] = { 64, 256, 1024 };

	for (int64_t mix_index = 0; mix_index < 2; ++mix_index)
	{
		for (int64_t num_threads : thread_counts)
		{
			for (int64_t working_set : working_sets)
				bench->Args({ num_threads, mix_index, working_set });
		}
	}

	bench->ArgNames({ "threads", "mix", "joblets" });
	bench->UseManualTime();
}

BENCHMARK(bm_counters_priority_footprint)->Apply(register_footprint_sweep);

//////////////////////////////////////////////////////////////////////////

// Measures cold cross-core steals over a shuffled pool (which defeats hardware prefetch).
//
// batch 0 runs an empty counted window to calibrate the counter-read bracket itself. True per-op
// cost is (window_at_N - window_at_0) / N. The companion queue arm runs the exact same window
// against per_priority_queue_t.
namespace
{
	// Fixed window count per point (see register_cold_steal_sweep).
	static constexpr uint32_t k_num_cold_windows = 2048;

	// Consecutive empty acquires before a consumer exits. Kept small so idle consumers do not spin
	// long or need a shared done flag inside the counted window.
	static constexpr uint32_t k_max_cold_idle_spins = 4;

	// Deterministic Fisher-Yates shuffle so access order stays identical across runs.
	void fill_shuffled_order(std::vector<uint32_t>& order, uint32_t count)
	{
		order.resize(count);
		for (uint32_t index = 0; index < count; ++index)
			order[index] = index;

		uint64_t state = 0x9E3779B97F4A7C15ull;
		for (uint32_t index = count; index > 1; --index)
		{
			state ^= state << 13; state ^= state >> 7; state ^= state << 17;
			const uint32_t pick = uint32_t(state % index);
			std::swap(order[index - 1], order[pick]);
		}
	}

	// Shared reporter so joblet and queue cold-steal arms emit identical counter names and units.
	void report_window(benchmark::State& state, const counter_values_t& totals, uint64_t num_windows, uint64_t num_ops)
	{
		for (uint32_t event_index = 0; event_index < counters().num_events(); ++event_index)
		{
			const double total = double(totals.values[event_index]);
			std::string name = counters().event_name(event_index);

			state.counters[name + "_per_window"] = num_windows != 0 ? total / double(num_windows) : 0.0;
			state.counters[name] = num_ops != 0 ? total / double(num_ops) : 0.0;
		}
	}
}

static void bm_counters_cold_steal(benchmark::State& state)
{
	static constexpr uint32_t k_producer_thread = 0;

	const uint32_t batch = uint32_t(state.range(0));
	const uint32_t num_consumers = uint32_t(state.range(1));
	const uint32_t num_threads = num_consumers + 1;

	if (!counters_ready(state))
		return;

	tree_t tree(num_threads);

	worker_team_t team(num_threads, &tree);
	joblet_pool_t<bench_joblet_t> pool(num_threads, std::max(batch, 1u));

	std::vector<uint32_t> order;
	fill_shuffled_order(order, std::max(batch, 1u));

	std::vector<counter_values_t> counters_by_consumer(num_threads);
	std::vector<uint64_t> removed_by_consumer(num_threads, 0);
	std::vector<double> seconds_by_consumer(num_threads, 0.0);

	counter_values_t totals;
	uint64_t total_ops = 0;
	uint64_t num_windows = 0;
	uint64_t num_short_windows = 0;

	for (auto _ : state)
	{
		// Untimed producer fill on core 0 so all lines start Modified on a remote core.
		team.run([&](uint32_t thread_index)
			{
				if (thread_index != k_producer_thread)
					return;

				thread_context_t& context = team.context(thread_index);
				bench_joblet_t* joblets = pool.thread_slice(thread_index);

				for (uint32_t index = 0; index < batch; ++index)
					tree.add(context, joblets[order[index]], uint32_t(joblet_priority_t::normal));
			});

		double seconds = 0.0;
		uint64_t num_removed = 0;
		counter_values_t deltas;

		std::fill(removed_by_consumer.begin(), removed_by_consumer.end(), uint64_t(0));

		team.run([&](uint32_t thread_index)
			{
				if (thread_index == k_producer_thread)
					return;

				thread_context_t& context = team.context(thread_index);

				const bench_clock_t::time_point start = bench_clock_t::now();
				const counter_values_t before = counters().read();

				// Drain until k_max_cold_idle_spins consecutive misses. Avoids a shared done flag
				// inside the counted window so consumers only touch scheduler state.
				uint64_t count = 0;
				for (uint32_t idle = 0; idle < k_max_cold_idle_spins; )
				{
					if (tree.try_remove(context) != nullptr) [[likely]]
					{
						++count;
						idle = 0;
					}
					else
						++idle;
				}

				const counter_values_t after = counters().read();
				const bench_clock_t::time_point end = bench_clock_t::now();

				counters_by_consumer[thread_index] = after - before;
				removed_by_consumer[thread_index] = count;

				seconds_by_consumer[thread_index] = elapsed_seconds(start, end);
			});

		for (uint32_t consumer = 1; consumer < num_threads; ++consumer)
		{
			for (uint32_t event_index = 0; event_index < counters().num_events(); ++event_index)
				deltas.values[event_index] += counters_by_consumer[consumer].values[event_index];

			num_removed += removed_by_consumer[consumer];
			seconds = std::max(seconds, seconds_by_consumer[consumer]);
		}

		for (uint32_t event_index = 0; event_index < counters().num_events(); ++event_index)
			totals.values[event_index] += deltas.values[event_index];

		total_ops += num_removed;
		num_short_windows += (num_removed != batch) ? 1 : 0;
		++num_windows;

		state.SetIterationTime(seconds);

		drain_tree(state, team);
	}

	report_window(state, totals, num_windows, total_ops);

	// Must be 0 for valid per-op denominators (all batch items drained per window).
	state.counters["short_windows"] = double(num_short_windows);

	report_barrier_parks(state, team);
}

static void register_cold_steal_sweep(benchmark::internal::Benchmark* bench)
{
	// Batch 0 calibrates the counter-read bracket; 1 and 64 span single-item and amortized steals.
	const int64_t max_consumers = std::max(int64_t(num_performance_cores()) - 1, int64_t(1));

	for (int64_t batch : { int64_t(0), int64_t(1), int64_t(64) })
		for (int64_t consumers = 1; consumers <= max_consumers; ++consumers)
			bench->Args({ batch, consumers });

	bench->ArgNames({ "batch", "consumers" });
	bench->UseManualTime();

	// Fixed iteration count because batch 0 and 1 are dominated by barrier cost; auto-calibration
	// would run tens of millions of windows. Equal window counts also make batch 0 directly
	// subtractable without scale adjustment.
	bench->Iterations(k_num_cold_windows);
}

BENCHMARK(bm_counters_cold_steal)->Apply(register_cold_steal_sweep);


//////////////////////////////////////////////////////////////////////////

// Counter arm of bm_task_graph: brackets one full DAG traversal across all four shapes and
// weights 0 and 64.
//
// Compares stencil against random (with independent and all_to_all as controls) to diagnose
// per-node cycle and miss differences. Weight 64 isolates the extra stall seen on payload rows.
static void bm_counters_graph_shape(benchmark::State& state)
{
	const uint32_t num_threads = uint32_t(state.range(0));
	const uint32_t shape_index = uint32_t(state.range(1));
	const uint32_t weight = uint32_t(state.range(2));
	const dag_shape_t& shape = k_dag_shapes[shape_index];

	if (!counters_ready(state))
		return;

	const dag_topology_t topology = build_dag_topology(shape);

	tree_t tree(num_threads);

	// Static fast-path guard (same as bm_task_graph) so spill paths do not enter these counters.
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
	std::vector<counter_values_t> counters_by_thread(num_threads);

	// Custom iteration loop (instead of counted_sweep_t) because each round needs an untimed reset
	// pass before the counted traversal.
	counter_values_t totals;
	uint64_t total_ops = 0;

	for (auto _ : state)
	{
		done.store(false, std::memory_order_relaxed);	// Relaxed: worker_team_t barrier orders writes
		timed_out.store(false, std::memory_order_relaxed);

		// Untimed reset pass so each round starts from clean in-degrees.
		team.run([&](uint32_t thread_index)
			{
				reset_pending_deps(nodes.get(), topology, thread_index, num_threads);
			});

		check_fast_path(state, team);

		const double seconds = team.run([&](uint32_t thread_index)
			{
				thread_context_t& context = team.context(thread_index);
				joblet_scheduler_t policy{ tree, context };

				const bench_clock_t::time_point watchdog = team.deadline() + k_graph_traversal_timeout;

				// Bracket source submit inside the counters to match bm_task_graph's clock.
				const counter_values_t before = counters().read();

				for (uint32_t index = thread_index; index < topology.num_sources; index += num_threads)
					policy.publish(nodes[index], joblet_priority_t::normal);

				run_dag_traversal(policy, nodes.get(), topology, weight, done, timed_out,
					publish_groups[thread_index], watchdog, ops_by_thread[thread_index],
					missed_by_thread[thread_index]);

				counters_by_thread[thread_index] = counters().read() - before;
			});

		if (timed_out.load(std::memory_order_relaxed))
		{
			state.SkipWithError("The traversal did not finish before the watchdog");
			break;
		}

		for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
		{
			for (uint32_t event_index = 0; event_index < counters().num_events(); ++event_index)
				totals.values[event_index] += counters_by_thread[thread_index].values[event_index];
		}

		total_ops = 0;
		for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
			total_ops += ops_by_thread[thread_index];

		state.SetIterationTime(seconds);
	}

	if (total_ops == 0)
		return;

	// Sum across threads and divide by total visited nodes so every node has equal weight.
	for (uint32_t event_index = 0; event_index < counters().num_events(); ++event_index)
		state.counters[counters().event_name(event_index)] = double(totals.values[event_index]) / double(total_ops);

	// Report miss_pct beside cycles so idle spin can be separated from dispatch cost.
	state.counters["miss_pct"] = miss_percentage(missed_by_thread, ops_by_thread);

	report_barrier_parks(state, team);
}

static void register_counter_graph_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	for (int64_t shape_index = 0; shape_index < int64_t(k_num_dag_shapes); ++shape_index)
	{
		// Weight 0 and 64 match bm_task_graph's two weight points.
		for (int64_t weight : { int64_t(0), int64_t(64) })
		{
			// Match bm_task_graph's thread points directly.
			for (int64_t num_threads : { int64_t(1), max_threads / 2, max_threads })
			{
				if (num_threads >= 1)
					bench->Args({ num_threads, shape_index, weight });
			}
		}
	}

	bench->ArgNames({ "threads", "shape", "weight" });
	bench->UseManualTime();

	// Five repetitions per point (median reported) because single-run miss_pct varies widely
	// (2.7% to 30.7% across 20 runs) and moves cycle counts with it.
	bench->Repetitions(k_graph_shape_repetitions);
	bench->ReportAggregatesOnly(true);
}

BENCHMARK(bm_counters_graph_shape)->Apply(register_counter_graph_sweep);


#if defined(JOBLET_BENCH_COMPARE_TBB)

// Counter arm of bm_counters_cold_steal against per_priority_queue_t (same shuffle, batch sweep,
// and batch-0 bracket calibration). Both arms search normal priority across empty higher levels.
static void bm_counters_tbb_q_cold_pop(benchmark::State& state)
{
	static constexpr uint32_t k_producer_thread = 0;

	const uint32_t batch = uint32_t(state.range(0));
	const uint32_t num_consumers = uint32_t(state.range(1));
	const uint32_t num_threads = num_consumers + 1;

	if (!counters_ready(state))
		return;

	worker_team_t team(num_threads);
	joblet_pool_t<bench_joblet_t> pool(num_threads, std::max(batch, 1u));
	per_priority_queue_t queues(num_threads, num_threads);

	std::vector<uint32_t> order;
	fill_shuffled_order(order, std::max(batch, 1u));

	std::vector<counter_values_t> counters_by_consumer(num_threads);
	std::vector<uint64_t> removed_by_consumer(num_threads, 0);
	std::vector<double> seconds_by_consumer(num_threads, 0.0);

	counter_values_t totals;
	uint64_t total_ops = 0;
	uint64_t num_windows = 0;
	uint64_t num_short_windows = 0;

	for (auto _ : state)
	{
		team.run([&](uint32_t thread_index)
			{
				if (thread_index != k_producer_thread)
					return;

				bench_joblet_t* joblets = pool.thread_slice(thread_index);

				for (uint32_t index = 0; index < batch; ++index)
					queues.push(k_producer_thread, joblet_priority_t::normal, &joblets[order[index]]);
			});

		double seconds = 0.0;
		uint64_t num_removed = 0;
		counter_values_t deltas;

		std::fill(removed_by_consumer.begin(), removed_by_consumer.end(), uint64_t(0));

		team.run([&](uint32_t thread_index)
			{
				if (thread_index == k_producer_thread)
					return;

				const bench_clock_t::time_point start = bench_clock_t::now();
				const counter_values_t before = counters().read();

				uint64_t count = 0;
				for (uint32_t idle = 0; idle < k_max_cold_idle_spins; )
				{
					if (queues.try_pop(thread_index) != nullptr) [[likely]]
					{
						++count;
						idle = 0;
					}
					else
						++idle;
				}

				const counter_values_t after = counters().read();
				const bench_clock_t::time_point end = bench_clock_t::now();

				counters_by_consumer[thread_index] = after - before;
				removed_by_consumer[thread_index] = count;

				seconds_by_consumer[thread_index] = elapsed_seconds(start, end);
			});

		for (uint32_t consumer = 1; consumer < num_threads; ++consumer)
		{
			for (uint32_t event_index = 0; event_index < counters().num_events(); ++event_index)
				deltas.values[event_index] += counters_by_consumer[consumer].values[event_index];

			num_removed += removed_by_consumer[consumer];
			seconds = std::max(seconds, seconds_by_consumer[consumer]);
		}

		for (uint32_t event_index = 0; event_index < counters().num_events(); ++event_index)
			totals.values[event_index] += deltas.values[event_index];

		total_ops += num_removed;
		num_short_windows += (num_removed != batch) ? 1 : 0;
		++num_windows;

		state.SetIterationTime(seconds);
	}

	report_window(state, totals, num_windows, total_ops);

	// Must be 0 for valid per-op denominators (all batch items drained per window).
	state.counters["short_windows"] = double(num_short_windows);

	report_barrier_parks(state, team);
}

BENCHMARK(bm_counters_tbb_q_cold_pop)->Apply(register_cold_steal_sweep)->Name("bm_counters_tbb_q_cold_pop/queues:per_priority");

//////////////////////////////////////////////////////////////////////////

// Queue control for bm_counters_graph_shape on per_thread_queue_t (every node publishes at
// normal priority). Separates graph costs from joblet tree costs across stencil and random.
static void bm_counters_tbb_q_graph_shape(benchmark::State& state)
{
	const uint32_t num_threads = uint32_t(state.range(0));
	const uint32_t shape_index = uint32_t(state.range(1));
	const uint32_t weight = uint32_t(state.range(2));
	const dag_shape_t& shape = k_dag_shapes[shape_index];

	if (!counters_ready(state))
		return;

	const dag_topology_t topology = build_dag_topology(shape);

	// Null tree: queues have no fixed capacity, so no frontier guard is needed.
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
	std::vector<counter_values_t> counters_by_thread(num_threads);

	counter_values_t totals;
	uint64_t total_ops = 0;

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

				const bench_clock_t::time_point watchdog = team.deadline() + k_graph_traversal_timeout;

				const counter_values_t before = counters().read();

				for (uint32_t index = thread_index; index < topology.num_sources; index += num_threads)
					policy.publish(nodes[index], joblet_priority_t::normal);

				run_dag_traversal(policy, nodes.get(), topology, weight, done, timed_out,
					publish_groups[thread_index], watchdog, ops_by_thread[thread_index],
					missed_by_thread[thread_index]);

				counters_by_thread[thread_index] = counters().read() - before;
			});

		if (timed_out.load(std::memory_order_relaxed))
		{
			state.SkipWithError("The traversal did not finish before the watchdog");
			break;
		}

		for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
		{
			for (uint32_t event_index = 0; event_index < counters().num_events(); ++event_index)
				totals.values[event_index] += counters_by_thread[thread_index].values[event_index];
		}

		total_ops = 0;
		for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
			total_ops += ops_by_thread[thread_index];

		state.SetIterationTime(seconds);
	}

	if (total_ops == 0)
		return;

	for (uint32_t event_index = 0; event_index < counters().num_events(); ++event_index)
		state.counters[counters().event_name(event_index)] = double(totals.values[event_index]) / double(total_ops);

	state.counters["miss_pct"] = miss_percentage(missed_by_thread, ops_by_thread);

	report_barrier_parks(state, team);
}

BENCHMARK(bm_counters_tbb_q_graph_shape)->Apply(register_counter_graph_sweep)->Name("bm_counters_tbb_q_graph_shape/queues:per_thread");

#endif	// JOBLET_BENCH_COMPARE_TBB

#endif
