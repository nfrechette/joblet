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

#include "bench_mpsc_workload.h"

using namespace joblet;
using namespace joblet_bench;

//////////////////////////////////////////////////////////////////////////

namespace
{
	template<class tree_type>
	void run_mpsc_row(benchmark::State& state, uint32_t num_subtrees)
	{
		const uint32_t num_producers = uint32_t(state.range(0));
		const priority_mix_t& mix = k_priority_mixes[state.range(1)];
		const uint32_t num_threads = num_producers + 1;

		tree_type tree(num_subtrees);

		basic_worker_team_t<tree_type> team(num_threads, &tree);
		joblet_pool_t<mpsc_joblet_t> pool(num_threads, k_mpsc_joblets_per_producer);
		bench_accumulator_t accumulator;

		// Ring 0 belongs to the consumer and stays empty. Allocate on the heap because each histogram
		// is 64 KB.
		std::vector<mpsc_return_ring_t> rings(num_threads);
		std::vector<latency_histogram_t> histograms(k_num_priorities);
		std::vector<padded_random_state_t> random_states(num_threads);

		for (uint32_t thread_index = 1; thread_index < num_threads; ++thread_index)
		{
			rings[thread_index].reset(pool.thread_slice(thread_index), thread_index);
			random_states[thread_index].value = 0x9e3779b9u + (thread_index * 0x85ebca6bu);
		}

		std::vector<uint64_t> num_added(num_threads, 0);
		std::vector<uint64_t> num_waited(num_threads, 0);
		uint64_t num_removed = 0;
		uint64_t num_missed = 0;
		uint32_t round = 0;

		for (auto _ : state)
		{
			++round;

			uint64_t window_removed = 0;

			const double seconds = team.run([&](uint32_t thread_index)
				{
					auto& context = team.context(thread_index);
					mpsc_tree_scheduler_t<tree_type> scheduler{ tree, context };

					if (thread_index == k_mpsc_consumer_thread)
					{
						const mpsc_consumer_result_t result = run_mpsc_consumer(scheduler, rings.data(), round,
							team.deadline(), histograms.data());

						window_removed = result.num_removed;
						num_missed += result.num_missed;
						return;
					}

					const mpsc_producer_result_t result = run_mpsc_producer(scheduler, rings[thread_index], mix,
						random_states[thread_index].value, round, team.deadline());

					num_added[thread_index] += result.num_added;
					num_waited[thread_index] += result.num_waited;
				});

			state.SetIterationTime(seconds);
			accumulator.add(seconds, window_removed);
			num_removed += window_removed;
		}

		uint64_t total_added = 0;
		uint64_t total_waited = 0;
		for (uint32_t thread_index = 1; thread_index < num_threads; ++thread_index)
		{
			total_added += num_added[thread_index];
			total_waited += num_waited[thread_index];
		}

		// Report which side limits throughput: misses mean the consumer waits for producers, and stalls
		// mean producers filled their joblet rings.
		const uint64_t num_attempts = num_removed + num_missed;
		state.counters["miss_pct"] = num_attempts != 0 ? (100.0 * double(num_missed)) / double(num_attempts) : 0.0;
		state.counters["stall_pct"] = total_added != 0 ? (100.0 * double(total_waited)) / double(total_added) : 0.0;

		std::vector<latency_histogram_t> all_samples(1);
		report_mpsc_latency(state, histograms.data(), all_samples[0]);

		check_fast_path(state, team);
		drain_tree(state, team);

		report_barrier_parks(state, team);
		accumulator.report(state);
	}
}

//////////////////////////////////////////////////////////////////////////

// Measure N producers that add work and one consumer that removes work in priority order. This
// workload tests single_tree_t (no root level) against a default tree and against oneTBB
// per-priority concurrent queues (bm_tbb_q_mpsc in bench_tbb_queue.cpp).
//
// Each producer owns 32 joblets and reuses one only after the consumer returns it, which bounds
// in-flight work to 32 joblets per producer. Priorities come from k_priority_mixes. See
// bench_mpsc_workload.h.
//
// items_per_second reports consumer removals. miss_pct is the share of empty removals (producers
// cannot keep up). stall_pct is the share of adds that wait for a returned joblet (the consumer
// cannot keep up).
//
// Latency measures add to dispatch for 1 in 16 adds, split into per-priority histograms. Under the
// realistic mix, strict priority serves realtime work first and low work last. A low joblet can
// wait until every producer fills its ring, so its tail can saturate the histogram upper bound.
//
// Structure arms:
//  * single_subtree: single_tree_t (no root level).
//  * one_subtree: tree_t with one subtree (isolates root-level cost against single_subtree).
//  * subtree_per_producer: tree_t with one subtree per thread (producers add locally; the consumer
//    steals).
static void bm_mpsc_single_subtree(benchmark::State& state)
{
	run_mpsc_row<single_tree_t>(state, 1);
}

static void bm_mpsc_one_subtree(benchmark::State& state)
{
	run_mpsc_row<tree_t>(state, 1);
}

static void bm_mpsc_subtree_per_producer(benchmark::State& state)
{
	run_mpsc_row<tree_t>(state, std::min(uint32_t(state.range(0)) + 1, tree_t::k_max_subtrees));
}

BENCHMARK(bm_mpsc_single_subtree)->Name("bm_mpsc/structure:single_subtree")->Apply(register_mpsc_sweep);
BENCHMARK(bm_mpsc_one_subtree)->Name("bm_mpsc/structure:one_subtree")->Apply(register_mpsc_sweep);
BENCHMARK(bm_mpsc_subtree_per_producer)->Name("bm_mpsc/structure:subtree_per_producer")->Apply(register_mpsc_sweep);
