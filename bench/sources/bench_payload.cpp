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

#include <atomic>
#include <vector>

using namespace joblet;
using namespace joblet_bench;

// Run the payload in a tight loop with no scheduler as a baseline for the payload rows. The
// difference between a scheduler row and this row shows inter-job overhead and the out-of-order
// overlap lost when scheduler code runs between jobs.
//
// This row is not a lower bound for every payload kind. A memory-bound pointer chase can overlap
// misses across back-to-back calls here, whereas scheduler code breaks that overlap. For those
// kinds, compare scheduler rows directly against one another. See payload_kind_t in bench_utils.h.
static void run_payload_inline(benchmark::State& state, uint32_t num_threads, uint32_t weight)
{
	worker_team_t team(num_threads);
	bench_accumulator_t accumulator;

	std::vector<uint64_t> calls_by_thread(num_threads, 0);
	uint64_t previous_total_calls = 0;

	for (auto _ : state)
	{
		const double seconds = team.run([&](uint32_t thread_index)
			{
				const bench_clock_t::time_point deadline = team.deadline();
				uint64_t num_calls = 0;

				do
				{
					for (uint32_t call_index = 0; call_index < k_ops_per_deadline_check; ++call_index)
						spin_job<true>(weight);

					num_calls += k_ops_per_deadline_check;
				} while (bench_clock_t::now() < deadline);

				calls_by_thread[thread_index] += num_calls;
			});

		uint64_t total_calls = 0;
		for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
			total_calls += calls_by_thread[thread_index];

		state.SetIterationTime(seconds);
		accumulator.add(seconds, total_calls - previous_total_calls);
		previous_total_calls = total_calls;
	}

	report_barrier_parks(state, team);
	accumulator.report(state);
}

[[maybe_unused]] static const bool k_payload_inline_rows = register_payload_rows("bm_payload_inline",
	[](benchmark::State& state, uint32_t weight) { run_payload_inline(state, uint32_t(state.range(0)), weight); });
