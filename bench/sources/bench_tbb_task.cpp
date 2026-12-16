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

// Comparison benchmarks against the oneTBB task scheduler (task_group and task_arena).
// Compiles out unless JOBLET_BENCH_COMPARE_TBB is defined via make.py -compare_tbb.
//
// oneTBB owns its worker threads and provides no try_remove operation. Every benchmark here
// measures a full round trip: submit, steal, dispatch, and destroy. Because task_group::run
// allocates a task on every call and offers no reusable handle, these rows compare most directly
// to joblet and bm_wc_create_pair rather than bm_wc_pair.
//
// Priority rows are omitted here because oneTBB sets priority per arena (three levels) rather
// than per task. See bench_tbb_queue.cpp for priority queue policies built on tbb::concurrent_queue.

#if defined(JOBLET_BENCH_COMPARE_TBB)

#include "bench_tbb_utils.h"
#include "bench_utils.h"

#include <oneapi/tbb/task_arena.h>
#include <oneapi/tbb/task_group.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

using namespace joblet;
using namespace joblet_bench;

// Matches Work Contracts' driver population and bm_wc_scaling_local.
static constexpr uint32_t k_population = 8192;

// Matches bench_fairness.cpp.
static constexpr uint32_t k_population_per_thread = 1024;

// Large steal batch that amortizes oneTBB worker wakeup cost. See bm_tbb_task_scaling_steal.
static constexpr uint32_t k_amortised_steal_batch = 128 * 1024;

// Watchdog timeout for the steal producer wait. Because the producer does not run tasks, an arena
// with no active workers would hang indefinitely without this bound.
static constexpr std::chrono::seconds k_task_completion_timeout{ 30 };

namespace
{
	// Per-slot service count arrays for bm_tbb_task_fairness, isolated on separate cache lines so
	// workers do not contend on a shared count array during the window.
	struct alignas(k_false_sharing_size) padded_counts_t
	{
		std::unique_ptr<uint64_t[]> value;
	};

	// Stores the deadline as an atomic integer tick count so all workers can publish the same
	// deadline and tasks on any thread can read it without a data race.
	int64_t now_count()
	{
		return bench_clock_t::now().time_since_epoch().count();
	}

	int64_t deadline_count(const worker_team_t& team)
	{
		return team.deadline().time_since_epoch().count();
	}

	// Empty callable so the benchmark measures scheduler overhead rather than payload work.
	struct empty_task_t
	{
		void operator()() const noexcept
		{
		}
	};

	// Task that submits a copy of itself until the window closes, as in bm_scaling_local and
	// bm_wc_scaling_local. Each re-arm allocates a new TBB task because oneTBB has no reusable
	// task handle. One task every k_ops_per_deadline_check reads the clock and sets the shared
	// stop flag to amortize clock overhead.
	struct rearm_task_t
	{
		tbb::task_group* group = nullptr;
		padded_counter_t* counters = nullptr;
		std::atomic<bool>* stop = nullptr;
		const std::atomic<int64_t>* deadline = nullptr;
		uint32_t weight = 0;

		void operator()() const
		{
			spin(weight);

			padded_counter_t& counter = counters[slot_index()];
			bump(counter);

			if ((counter.value.load(std::memory_order_relaxed) % k_ops_per_deadline_check) == 0)
			{
				if (now_count() >= deadline->load(std::memory_order_relaxed))
					stop->store(true, std::memory_order_relaxed);
			}

			if (!stop->load(std::memory_order_relaxed)) [[likely]]
				group->run(*this);
		}
	};

	// Per-slot latency batch state, isolated on its own cache line to prevent cache-line contention.
	struct alignas(k_false_sharing_size) padded_batch_t
	{
		uint64_t count = 0;
		int64_t start_count = 0;
	};

	// Re-arm task with per-slot latency batch timers for bm_tbb_task_latency.
	//
	// Because oneTBB invokes tasks directly without a caller drain loop, the batch timer lives
	// inside the task body. Each slot times k_latency_batch_size consecutive executions on that
	// slot. Kept separate from rearm_task_t so the extra branch does not affect throughput rows.
	struct timed_task_t
	{
		tbb::task_group* group = nullptr;
		padded_counter_t* counters = nullptr;
		padded_batch_t* batches = nullptr;
		latency_histogram_t* histograms = nullptr;
		std::atomic<bool>* stop = nullptr;
		const std::atomic<int64_t>* deadline = nullptr;
		uint32_t weight = 0;

		void operator()() const
		{
			spin(weight);

			const uint32_t slot = slot_index();
			padded_batch_t& batch = batches[slot];

			if (batch.count == 0)
				batch.start_count = now_count();

			++batch.count;

			if (batch.count == k_latency_batch_size)
			{
				// bench_clock_t uses nanosecond ticks on this platform.
				const int64_t batch_ns = now_count() - batch.start_count;

				histograms[slot].add(double(batch_ns) / double(k_latency_batch_size));
				batch.count = 0;
			}

			padded_counter_t& counter = counters[slot];
			bump(counter);

			if ((counter.value.load(std::memory_order_relaxed) % k_ops_per_deadline_check) == 0)
			{
				if (now_count() >= deadline->load(std::memory_order_relaxed))
					stop->store(true, std::memory_order_relaxed);
			}

			if (!stop->load(std::memory_order_relaxed)) [[likely]]
				group->run(*this);
		}
	};

	// Re-arm task that records per-task service counts for bm_tbb_task_fairness. Kept separate
	// from rearm_task_t so the extra store does not affect throughput rows.
	struct serviced_task_t
	{
		tbb::task_group* group = nullptr;
		padded_counts_t* counts = nullptr;
		padded_counter_t* counters = nullptr;
		std::atomic<bool>* stop = nullptr;
		const std::atomic<int64_t>* deadline = nullptr;
		uint32_t weight = 0;
		uint32_t task_index = 0;

		void operator()() const
		{
			spin(weight);

			const uint32_t slot = slot_index();

			counts[slot].value[task_index] += 1;

			padded_counter_t& counter = counters[slot];
			bump(counter);

			if ((counter.value.load(std::memory_order_relaxed) % k_ops_per_deadline_check) == 0)
			{
				if (now_count() >= deadline->load(std::memory_order_relaxed))
					stop->store(true, std::memory_order_relaxed);
			}

			if (!stop->load(std::memory_order_relaxed)) [[likely]]
				group->run(*this);
		}
	};

	// One task_group per thread on its own cache line. oneTBB does not guarantee safe concurrent
	// waits on a single group, and per-thread groups match joblet's per-thread seeds. Workers still
	// steal across groups because steal operates at the arena level.
	struct alignas(k_false_sharing_size) padded_task_group_t
	{
		tbb::task_group value;
	};

}

//////////////////////////////////////////////////////////////////////////

// Measures task submission alone, as the counterpart to bm_add and bm_wc_schedule.
//
// The arena has one master-reserved slot and no workers, so submitted tasks stay queued in the
// slot deque during the timed loop and drain in an untimed pass. This isolates task allocation,
// callable copy, and deque push.
static void bm_tbb_task_submit(benchmark::State& state)
{
	worker_team_t team(1);
	bench_accumulator_t accumulator;

	// Reserve the single slot for the caller thread so no worker runs tasks during the timed loop.
	tbb::task_arena arena(1, 1);
	tbb_qos_observer_t observer(arena);

	for (auto _ : state)
	{
		tbb::task_group group;

		const double seconds = team.run([&](uint32_t)
			{
				arena.execute([&]()
					{
						for (uint32_t index = 0; index < k_batch_size; ++index)
							group.run(empty_task_t{});
					});
			});

		state.SetIterationTime(seconds);
		accumulator.add(seconds, k_batch_size);

		// Drain outside the timer before task_group destruction.
		team.run([&](uint32_t)
			{
				arena.execute([&]() { group.wait(); });
			});
	}

	report_barrier_parks(state, team);
	accumulator.report(state);
}

BENCHMARK(bm_tbb_task_submit)->UseManualTime();

//////////////////////////////////////////////////////////////////////////

// Measures single-thread submit and execute round trip per task, as the counterpart to
// bm_add_remove_pair and bm_wc_create_pair.
//
// Each operation allocates a task, copies the callable, pushes, pops, invokes, and frees it.
// There is no resident parameter because TBB tasks do not share a slot leaf whose empty state
// changes mask maintenance cost.
static void bm_tbb_task_pair(benchmark::State& state)
{
	worker_team_t team(1);
	bench_accumulator_t accumulator;

	// Single master-reserved slot keeps all work on the caller thread.
	tbb::task_arena arena(1, 1);
	tbb_qos_observer_t observer(arena);

	for (auto _ : state)
	{
		tbb::task_group group;

		const double seconds = team.run([&](uint32_t)
			{
				arena.execute([&]()
					{
						for (uint32_t index = 0; index < k_batch_size; ++index)
							group.run(empty_task_t{});

						group.wait();
					});
			});

		state.SetIterationTime(seconds);
		accumulator.add(seconds, k_batch_size);
	}

	report_barrier_parks(state, team);
	accumulator.report(state);
}

BENCHMARK(bm_tbb_task_pair)->UseManualTime();

//////////////////////////////////////////////////////////////////////////

// Measures N threads over a self-re-arm population, as the counterpart to bm_scaling_local and
// bm_wc_scaling_local.
//
// Each worker_team_t thread enters the arena and waits on its own task_group, so all N threads run
// tasks for the window and oneTBB creates no extra workers.
static void bm_tbb_task_scaling_local(benchmark::State& state)
{
	const uint32_t num_threads = uint32_t(state.range(0));
	const uint32_t weight = uint32_t(state.range(1));

	worker_team_t team(num_threads);
	bench_accumulator_t accumulator;

	// Reserve all slots for worker_team_t threads so oneTBB does not spawn extra workers.
	tbb::task_arena arena(int(num_threads), num_threads);
	tbb_qos_observer_t observer(arena);

	std::unique_ptr<padded_task_group_t[]> groups(new padded_task_group_t[num_threads]);
	std::unique_ptr<padded_counter_t[]> counters(new padded_counter_t[num_threads]);

	std::atomic<bool> stop{ false };
	std::atomic<int64_t> deadline{ 0 };
	uint64_t previous_total_ops = 0;

	for (auto _ : state)
	{
		stop.store(false, std::memory_order_relaxed);

		const double seconds = team.run([&](uint32_t thread_index)
			{
				// Every worker publishes the same fixed round deadline before arena execution.
				deadline.store(deadline_count(team), std::memory_order_relaxed);

				tbb::task_group& group = groups[thread_index].value;

				const rearm_task_t task
				{
					&group,
					counters.get(),
					&stop,
					&deadline,
					weight,
				};

				arena.execute([&]()
					{
						// Seed this thread's share inside the window because TBB tasks can run as
						// soon as they are submitted.
						for (uint32_t index = thread_index; index < k_population; index += num_threads)
							group.run(task);

						group.wait();
					});
			});

		const uint64_t total_ops = total_of(counters.get(), num_threads);

		state.SetIterationTime(seconds);
		accumulator.add(seconds, total_ops - previous_total_ops);
		previous_total_ops = total_ops;
	}

	const std::vector<uint64_t> ops = ops_by_slot(counters.get(), num_threads);
	state.counters["thread_cv"] = coefficient_of_variation(ops.data(), num_threads);

	report_barrier_parks(state, team);
	accumulator.report(state);
}

static void register_thread_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	// Weights 0 and 64 match bm_wc_scaling_local and the scaling comparison tables.
	for (int64_t weight : { int64_t(0), int64_t(64) })
	{
		for (int64_t num_threads = 1; num_threads <= max_threads; ++num_threads)
			bench->Args({ num_threads, weight });
	}

	bench->ArgNames({ "threads", "weight" });
	bench->UseManualTime();
}

BENCHMARK(bm_tbb_task_scaling_local)->Apply(register_thread_sweep);

//////////////////////////////////////////////////////////////////////////

// Measures per-batch execution latency distribution for the local re-arm workload, as the
// counterpart to bm_scaling_latency, bm_tbb_q_latency, and bm_wc_latency.
//
// See timed_task_t for why the batch timer lives inside the task body.
static void bm_tbb_task_latency(benchmark::State& state)
{
	const uint32_t num_threads = uint32_t(state.range(0));
	const uint32_t weight = uint32_t(state.range(1));

	worker_team_t team(num_threads);
	bench_accumulator_t accumulator;

	tbb::task_arena arena(int(num_threads), num_threads);
	tbb_qos_observer_t observer(arena);

	std::unique_ptr<padded_task_group_t[]> groups(new padded_task_group_t[num_threads]);
	std::unique_ptr<padded_counter_t[]> counters(new padded_counter_t[num_threads]);
	std::unique_ptr<padded_batch_t[]> batches(new padded_batch_t[num_threads]);

	// One heap-allocated histogram per slot to avoid stack bloat and cache-line contention.
	std::vector<latency_histogram_t> histograms(num_threads);

	std::atomic<bool> stop{ false };
	std::atomic<int64_t> deadline{ 0 };
	uint64_t previous_total_ops = 0;

	for (auto _ : state)
	{
		stop.store(false, std::memory_order_relaxed);

		const double seconds = team.run([&](uint32_t thread_index)
			{
				deadline.store(deadline_count(team), std::memory_order_relaxed);

				tbb::task_group& group = groups[thread_index].value;

				const timed_task_t task
				{
					&group,
					counters.get(),
					batches.get(),
					histograms.data(),
					&stop,
					&deadline,
					weight,
				};

				arena.execute([&]()
					{
						for (uint32_t index = thread_index; index < k_population; index += num_threads)
							group.run(task);

						group.wait();
					});
			});

		const uint64_t total_ops = total_of(counters.get(), num_threads);

		state.SetIterationTime(seconds);
		accumulator.add(seconds, total_ops - previous_total_ops);
		previous_total_ops = total_ops;
	}

	latency_histogram_t merged;
	for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
		merged.merge(histograms[thread_index]);

	merged.report(state);

	const std::vector<uint64_t> ops = ops_by_slot(counters.get(), num_threads);
	state.counters["thread_cv"] = coefficient_of_variation(ops.data(), num_threads);

	report_barrier_parks(state, team);
	accumulator.report(state);
}

static void register_latency_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	// Weight 0 only, as in bm_scaling_latency.
	for (int64_t num_threads = 1; num_threads <= max_threads; ++num_threads)
		bench->Args({ num_threads, 0 });

	bench->ArgNames({ "threads", "weight" });
	bench->UseManualTime();
}

BENCHMARK(bm_tbb_task_latency)->Apply(register_latency_sweep);

//////////////////////////////////////////////////////////////////////////

// Measures one producer that feeds N consumers, as the counterpart to bm_scaling_steal and
// bm_wc_scaling_steal.
//
// The producer holds the master-reserved slot and spins on per-slot completion counters instead of
// a call to task_group::wait(), which would make it execute tasks.
//
// Two batch sizes are swept: k_batch_size (where TBB worker wakeup from sleep dominates) and
// k_amortised_steal_batch (which amortizes wakeup to isolate steal throughput).
//
// Unlike joblet and Work Contracts, task submission happens inside the timed window because TBB
// tasks can run immediately on submit. One consumer also runs the spawn loop (see enqueue comment),
// and the producer spin occupies one core.
static void bm_tbb_task_scaling_steal(benchmark::State& state)
{
	const uint32_t num_consumers = uint32_t(state.range(0));
	const uint32_t batch_size = uint32_t(state.range(1));
	const uint32_t num_slots = num_consumers + 1;

	worker_team_t team(1);
	bench_accumulator_t accumulator;

	// Raise market parallelism before arena construction for the non-consumer producer slot.
	ensure_tbb_market();

	// Reserve slot 0 for the producer and allocate one worker per consumer.
	tbb::task_arena arena(int(num_slots), 1);
	tbb_qos_observer_t observer(arena);

	std::unique_ptr<padded_counter_t[]> counters(new padded_counter_t[num_slots]);

	uint64_t previous_total_ops = 0;
	bool timed_out = false;

	for (auto _ : state)
	{
		tbb::task_group group;

		const uint64_t target_ops = previous_total_ops + batch_size;

		const double seconds = team.run([&](uint32_t)
			{
				padded_counter_t* slot_counters = counters.get();

				// Enqueue the spawn loop onto a worker rather than run it from the producer thread.
				//
				// If the producer spawns directly into its own deque and never calls wait(), a
				// worker that sleeps after failed steals can strand a task in the producer deque
				// indefinitely. When we enqueue the spawn task, the batch lives in a worker deque
				// whose owner drains any unstealed tail, which guarantees termination. We pay the
				// slower arena.enqueue mailbox path once per batch instead of once per task.
				arena.enqueue([slot_counters, batch_size, &group]()
					{
						for (uint32_t index = 0; index < batch_size; ++index)
						{
							group.run([slot_counters]()
								{
									bump(slot_counters[slot_index()]);
								});
						}
					}, group);

				// Spin on per-slot counters rather than call task_group::wait() so this thread does
				// not run tasks. Per-slot counters avoid a single shared counter cache line. Use
				// spin_backoff_t to pause and check the completion timeout without a tight yield loop.
				const bench_clock_t::time_point completion_deadline =
					bench_clock_t::now() + k_task_completion_timeout;

				spin_backoff_t backoff;

				while (total_of(slot_counters, num_slots) != target_ops)
				{
					if (backoff.pause())
					{
						backoff.reset();

						// Yield once per backoff budget so a TBB worker on the same core can run.
						std::this_thread::yield();

						if (bench_clock_t::now() >= completion_deadline)
						{
							timed_out = true;
							break;
						}
					}
				}
			});

		const uint64_t total_ops = total_of(counters.get(), num_slots);

		state.SetIterationTime(seconds);
		accumulator.add(seconds, total_ops - previous_total_ops);
		previous_total_ops = total_ops;

		// Required before task_group destruction. Returns immediately on normal completion, or
		// drains stranded tasks on timeout.
		team.run([&](uint32_t)
			{
				arena.execute([&]() { group.wait(); });
			});

		if (timed_out)
		{
			state.SkipWithError("TBB arena did not drain the batch within the completion timeout");
			break;
		}
	}

	// Exclude slot 0 (the producer) so thread_cv reflects consumer balance only.
	const std::vector<uint64_t> ops = ops_by_slot(counters.get(), num_slots);
	state.counters["thread_cv"] = coefficient_of_variation(ops.data() + 1, num_consumers);

	report_barrier_parks(state, team);
	accumulator.report(state);
}

static void register_consumer_sweep(benchmark::internal::Benchmark* bench)
{
	// Reserve one core for the producer.
	const int64_t max_consumers = int64_t(num_performance_cores()) - 1;

	// Small batch exposes worker wakeup cost; large batch amortizes wakeup cost.
	for (int64_t batch_size : { int64_t(k_batch_size), int64_t(k_amortised_steal_batch) })
	{
		for (int64_t num_consumers = 1; num_consumers <= max_consumers; ++num_consumers)
			bench->Args({ num_consumers, batch_size });
	}

	bench->ArgNames({ "consumers", "batch" });
	bench->UseManualTime();
}

BENCHMARK(bm_tbb_task_scaling_steal)->Apply(register_consumer_sweep);

//////////////////////////////////////////////////////////////////////////

// Measures one producer that submits while N consumers run tasks, as the counterpart to
// bm_scaling_stream. Uses the same shared flow control to hold the same residency band.
//
// The producer uses arena.enqueue() into the shared FIFO rather than a local deque spawn. A
// producer that never returns to the scheduler would force every consumer to acquire the steal
// lock on one deque. arena.enqueue() is slower per call, but it is the standard path for an
// external producer thread in oneTBB.
static void bm_tbb_task_scaling_stream(benchmark::State& state)
{
	const uint32_t num_consumers = uint32_t(state.range(0));
	const uint32_t weight = uint32_t(state.range(1));
	const uint32_t num_slots = num_consumers + 1;

	const uint32_t num_streamed = k_stream_per_consumer * num_consumers;

	worker_team_t team(1);
	bench_accumulator_t accumulator;

	// Raise market parallelism before arena construction for the non-consumer producer slot.
	ensure_tbb_market();

	tbb::task_arena arena(int(num_slots), 1);
	tbb_qos_observer_t observer(arena);

	std::unique_ptr<padded_counter_t[]> counters(new padded_counter_t[num_slots]);

	uint64_t num_stalled_adds = 0;
	uint64_t num_adds = 0;

	uint64_t previous_total_ops = 0;
	bool timed_out = false;
	bool starved = false;

	for (auto _ : state)
	{
		tbb::task_group group;

		const uint64_t base_ops = previous_total_ops;
		const uint64_t target_ops = previous_total_ops + num_streamed;

		const double seconds = team.run([&](uint32_t)
			{
				padded_counter_t* slot_counters = counters.get();

				// Offset by base_ops because slot counters accumulate across iterations.
				uint64_t num_done = base_ops;

				for (uint32_t index = 0; index < num_streamed; ++index)
				{
					const uint64_t num_added = base_ops + index;

					// Check against a cached count first to keep reads of consumer counter lines rare.
					if ((num_added - num_done) >= k_max_resident) [[unlikely]]
					{
						++num_stalled_adds;

						num_done = wait_for_room(slot_counters, num_slots, num_added);

						if (num_done == k_producer_stalled) [[unlikely]]
						{
							starved = true;
							break;
						}
					}

					arena.enqueue([slot_counters, weight]()
						{
							// Run payload before count update so the producer does not treat an
							// unfinished task as done.
							spin(weight);
							bump(slot_counters[slot_index()]);
						}, group);

					++num_adds;
				}

				if (starved)
					return;

				// Spin on per-slot counters so the producer does not execute tasks.
				const bench_clock_t::time_point completion_deadline =
					bench_clock_t::now() + k_task_completion_timeout;

				spin_backoff_t backoff;

				while (total_of(slot_counters, num_slots) != target_ops)
				{
					if (backoff.pause())
					{
						backoff.reset();

						// Yield once per backoff budget so a TBB worker on the same core can run.
						std::this_thread::yield();

						if (bench_clock_t::now() >= completion_deadline)
						{
							timed_out = true;
							break;
						}
					}
				}
			});

		const uint64_t total_ops = total_of(counters.get(), num_slots);

		state.SetIterationTime(seconds);
		accumulator.add(seconds, total_ops - previous_total_ops);

		// Required before task_group destruction. Drains any unfinished tasks on timeout.
		team.run([&](uint32_t)
			{
				arena.execute([&]() { group.wait(); });
			});

		previous_total_ops = total_of(counters.get(), num_slots);

		if (starved)
		{
			state.SkipWithError("The producer never got room, the consumers are not draining");
			break;
		}

		if (timed_out)
		{
			state.SkipWithError("TBB arena did not drain the stream within the completion timeout");
			break;
		}
	}

	// Exclude slot 0 (the producer) so thread_cv reflects consumer balance only.
	const std::vector<uint64_t> ops = ops_by_slot(counters.get(), num_slots);
	state.counters["thread_cv"] = coefficient_of_variation(ops.data() + 1, num_consumers);
	state.counters["stall_pct"] = num_adds != 0 ? ((100.0 * double(num_stalled_adds)) / double(num_adds)) : 0.0;

	report_barrier_parks(state, team);
	accumulator.report(state);
}

static void register_task_stream_sweep(benchmark::internal::Benchmark* bench)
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

BENCHMARK(bm_tbb_task_scaling_stream)->Apply(register_task_stream_sweep);

//////////////////////////////////////////////////////////////////////////

// Measures service fairness over a self-re-arm population, as the counterpart to bench_fairness.cpp.
// Reports task_cv, thread_cv, and coverage_failure_pct.
//
// Because a TBB worker pops from the LIFO end of its own deque, a task that re-arms itself can run
// repeatedly while older tasks wait for a steal. There is no inflight parameter because oneTBB
// invokes tasks directly rather than return handles to the caller, so this row matches inflight 1.
// Counts exclude the initial seeded execution of each task (see below).
static void bm_tbb_task_fairness(benchmark::State& state)
{
	const uint32_t num_threads = uint32_t(state.range(0));
	const uint32_t weight = uint32_t(state.range(1));
	const uint32_t population = num_threads * k_population_per_thread;

	worker_team_t team(num_threads);
	bench_accumulator_t accumulator;

	tbb::task_arena arena(int(num_threads), num_threads);
	tbb_qos_observer_t observer(arena);

	std::unique_ptr<padded_task_group_t[]> groups(new padded_task_group_t[num_threads]);
	std::unique_ptr<padded_counter_t[]> counters(new padded_counter_t[num_threads]);
	std::unique_ptr<padded_counts_t[]> counts(new padded_counts_t[num_threads]);

	for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
		counts[thread_index].value.reset(new uint64_t[population]());

	std::atomic<bool> stop{ false };
	std::atomic<int64_t> deadline{ 0 };
	uint64_t previous_total_ops = 0;
	uint64_t num_rounds = 0;

	for (auto _ : state)
	{
		stop.store(false, std::memory_order_relaxed);
		++num_rounds;

		const double seconds = team.run([&](uint32_t thread_index)
			{
				deadline.store(deadline_count(team), std::memory_order_relaxed);

				tbb::task_group& group = groups[thread_index].value;

				serviced_task_t task
				{
					&group,
					counts.get(),
					counters.get(),
					&stop,
					&deadline,
					weight,
					0,
				};

				arena.execute([&]()
					{
						// Stride initial submits across threads so tasks start spread across deques.
						for (uint32_t index = thread_index; index < population; index += num_threads)
						{
							task.task_index = index;
							group.run(task);
						}

						group.wait();
					});
			});

		const uint64_t total_ops = total_of(counters.get(), num_threads);

		state.SetIterationTime(seconds);
		accumulator.add(seconds, total_ops - previous_total_ops);
		previous_total_ops = total_ops;
	}

	std::vector<uint64_t> total_service_counts(population, 0);

	for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
	{
		const uint64_t* thread_counts = counts[thread_index].value.get();

		for (uint32_t index = 0; index < population; ++index)
			total_service_counts[index] += thread_counts[index];
	}

	// Subtract each task's initial seeded execution per round. In oneTBB, initial submission runs
	// every task once before any re-arm, which would force coverage_failure_pct to 0% regardless of
	// steady-state fairness. In joblet, initial add is not a service, so this subtraction aligns
	// both arms on the re-arm distribution.
	for (uint32_t index = 0; index < population; ++index)
		total_service_counts[index] -= std::min(total_service_counts[index], num_rounds);

	uint64_t num_never_serviced = 0;
	for (uint32_t index = 0; index < population; ++index)
	{
		if (total_service_counts[index] == 0)
			++num_never_serviced;
	}

	const std::vector<uint64_t> ops = ops_by_slot(counters.get(), num_threads);

	state.counters["task_cv"] = coefficient_of_variation(total_service_counts.data(), population);
	state.counters["thread_cv"] = coefficient_of_variation(ops.data(), num_threads);
	state.counters["coverage_failure_pct"] = (100.0 * double(num_never_serviced)) / double(population);

	report_barrier_parks(state, team);
	accumulator.report(state);
}

static void register_fairness_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	// Matches bench_fairness.cpp thread counts and weights without the inflight axis.
	for (int64_t weight : { int64_t(0), int64_t(64) })
	{
		for (int64_t num_threads : { int64_t(1), max_threads / 2, max_threads })
		{
			if (num_threads >= 1)
				bench->Args({ num_threads, weight });
		}
	}

	bench->ArgNames({ "threads", "weight" });
	bench->UseManualTime();
}

BENCHMARK(bm_tbb_task_fairness)->Apply(register_fairness_sweep);

#endif	// JOBLET_BENCH_COMPARE_TBB
