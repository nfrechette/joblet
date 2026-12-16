#pragma once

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

// Shared workload for bm_mpsc and bm_tbb_q_mpsc: N producers add joblets from a priority mix and
// one consumer removes them. This header contains no TBB types so both arms run the exact same
// loops and differ only in the target structure.
//
// Keep this workload out of bench_utils.h so other benchmark files do not pay to parse it.

#include "bench_utils.h"

#include <atomic>
#include <cstdint>

namespace joblet_bench
{
	// Maximum in-flight joblets per producer. With 31 producers, 32 joblets each totals 992 joblets
	// (under a quarter of one subtree). That leaves room for per-context free lists so single_tree_t
	// does not evict or spill. Must be a power of 2 for the return ring mask.
	static constexpr uint32_t k_mpsc_joblets_per_producer = 32;

	// Sample 1 in 16 adds for latency. Clock reads cost about 15.7 ns on M1, so a timestamp on every
	// add would distort producer throughput. Must be a power of 2.
	static constexpr uint32_t k_mpsc_sample_period = 16;

	// Thread 0 is the consumer; all other threads are producers.
	static constexpr uint32_t k_mpsc_consumer_thread = 0;

	// Joblet payload for MPSC rows. Align to a cache line because every joblet moves from a producer
	// to the consumer and back.
	struct alignas(k_false_sharing_size) mpsc_joblet_t : bench_joblet_t
	{
		// Timestamp when the producer added this joblet, or 0 if unsampled.
		int64_t issued_ns = 0;

		// Benchmark round for this sample. The consumer drops samples from earlier rounds so gaps
		// between timed windows do not skew latency.
		uint32_t round = 0;

		// Owner thread index that selects the return ring.
		uint32_t producer = 0;

		joblet_priority_t priority = joblet_priority_t::normal;
	};

	// Single-producer single-consumer ring that returns completed joblets from the consumer to one
	// producer.
	//
	// Use a ring instead of per-joblet flags for two reasons. First, a producer that waits polls one
	// cache line (published_tail) instead of 32 lines written by the consumer. Second, a strict
	// priority consumer returns joblets out of order. An in-order wait would block on a low joblet
	// while realtime joblets are free.
	//
	// This ring cannot overflow because each producer owns exactly k_mpsc_joblets_per_producer
	// joblets.
	struct alignas(k_false_sharing_size) mpsc_return_ring_t
	{
		static constexpr uint32_t k_index_mask = k_mpsc_joblets_per_producer - 1;

		// Written by the consumer and read by the producer.
		std::atomic<uint32_t> published_tail{ 0 };

		// Consumer tail on its own cache line so producer reads of published_tail do not contend with it.
		alignas(k_false_sharing_size) uint32_t consumer_tail = 0;

		// Producer state on its own cache line. It persists across windows along with in-flight joblets.
		alignas(k_false_sharing_size) uint32_t producer_head = 0;
		uint32_t producer_seen_tail = 0;

		alignas(k_false_sharing_size) mpsc_joblet_t* slots[k_mpsc_joblets_per_producer] = {};

		// Return all joblets in the slice to the producer before the first window.
		void reset(mpsc_joblet_t* joblets, uint32_t producer)
		{
			for (uint32_t index = 0; index < k_mpsc_joblets_per_producer; ++index)
			{
				joblets[index].producer = producer;
				slots[index] = &joblets[index];
			}

			consumer_tail = k_mpsc_joblets_per_producer;
			published_tail.store(k_mpsc_joblets_per_producer, std::memory_order_relaxed);
			producer_head = 0;
			producer_seen_tail = k_mpsc_joblets_per_producer;
		}

		// Return a joblet from the consumer. The release store publishes the slot to the producer.
		void give_back(mpsc_joblet_t* joblet)
		{
			const uint32_t tail = consumer_tail;
			slots[tail & k_index_mask] = joblet;
			consumer_tail = tail + 1;
			published_tail.store(tail + 1, std::memory_order_release);
		}
	};

	// Adapt any joblet_tree_t instantiation to the scheduler concept used by the MPSC loops.
	template<class tree_type>
	struct mpsc_tree_scheduler_t
	{
		tree_type& tree;
		typename tree_type::thread_context_t& context;

		joblet_t* try_acquire() { return tree.try_remove(context); }
		void publish(joblet_t& joblet, joblet_priority_t priority) { tree.add(context, joblet, uint32_t(priority)); }
	};

	// Per-window producer counters.
	struct mpsc_producer_result_t
	{
		uint64_t num_added = 0;

		// Number of adds that waited for the consumer to return a joblet.
		uint64_t num_waited = 0;
	};

	// Wait until the consumer returns a joblet or the deadline expires. Pause between reads so the
	// producer does not contend on published_tail in a tight loop.
	inline uint32_t wait_for_returned_joblet(const mpsc_return_ring_t& ring, uint32_t head,
		bench_clock_t::time_point deadline)
	{
		static constexpr uint32_t k_pauses_per_read = 16;
		static constexpr uint32_t k_reads_per_deadline_check = 64;

		while (true)
		{
			for (uint32_t read_index = 0; read_index < k_reads_per_deadline_check; ++read_index)
			{
				for (uint32_t pause_index = 0; pause_index < k_pauses_per_read; ++pause_index)
					cpu_relax();

				const uint32_t tail = ring.published_tail.load(std::memory_order_acquire);
				if (tail != head)
					return tail;
			}

			if (bench_clock_t::now() >= deadline)
				return head;
		}
	}

	// Run one producer window. Pop a joblet from the return ring, draw a priority, and publish it
	// until the deadline expires. Wait for the consumer when the ring is empty.
	template<typename scheduler_t>
	inline mpsc_producer_result_t run_mpsc_producer(scheduler_t scheduler, mpsc_return_ring_t& ring,
		const priority_mix_t& mix, uint32_t& random_state, uint32_t round, bench_clock_t::time_point deadline)
	{
		mpsc_producer_result_t result;

		// Cache ring indices in local variables for the window and write them back at the end.
		uint32_t head = ring.producer_head;
		uint32_t seen_tail = ring.producer_seen_tail;

		do
		{
			for (uint32_t op_index = 0; op_index < k_ops_per_deadline_check; ++op_index)
			{
				if (head == seen_tail)
				{
					seen_tail = ring.published_tail.load(std::memory_order_acquire);

					if (head == seen_tail)
					{
						++result.num_waited;

						seen_tail = wait_for_returned_joblet(ring, head, deadline);
						if (head == seen_tail)
							break;
					}
				}

				mpsc_joblet_t* joblet = ring.slots[head & mpsc_return_ring_t::k_index_mask];
				++head;

				const joblet_priority_t priority = draw_priority(mix, random_state);
				joblet->priority = priority;

				// The publish release store makes these fields visible to the consumer removal.
				if ((result.num_added & (k_mpsc_sample_period - 1)) == 0)
				{
					joblet->round = round;
					joblet->issued_ns = now_ns();
				}
				else
					joblet->issued_ns = 0;

				scheduler.publish(*joblet, priority);
				++result.num_added;
			}
		} while (bench_clock_t::now() < deadline);

		ring.producer_head = head;
		ring.producer_seen_tail = seen_tail;

		return result;
	}

	// Per-window consumer counters.
	struct mpsc_consumer_result_t
	{
		uint64_t num_removed = 0;
		uint64_t num_missed = 0;
	};

	// Run one consumer window. Remove, time, dispatch, and return joblets until the deadline expires.
	// Count empty removals as misses to show when producers cannot keep the consumer busy.
	//
	// Keep one latency histogram per priority so urgent work stays separate from lower priorities.
	template<typename scheduler_t>
	inline mpsc_consumer_result_t run_mpsc_consumer(scheduler_t scheduler, mpsc_return_ring_t* rings, uint32_t round,
		bench_clock_t::time_point deadline, latency_histogram_t* histograms_by_priority)
	{
		mpsc_consumer_result_t result;

		do
		{
			for (uint32_t op_index = 0; op_index < k_ops_per_deadline_check; ++op_index)
			{
				joblet_t* raw = scheduler.try_acquire();
				if (raw == nullptr) [[unlikely]]
				{
					++result.num_missed;
					continue;
				}

				mpsc_joblet_t* joblet = to_bench_joblet<mpsc_joblet_t>(raw);

				// Copy fields before give_back because the producer can reuse the joblet immediately.
				const int64_t issued_ns = joblet->issued_ns;
				const uint32_t sample_round = joblet->round;
				const uint32_t priority = uint32_t(joblet->priority);
				const uint32_t producer = joblet->producer;

				// Stop the latency sample right before dispatch, as probe_joblet_t does.
				if (issued_ns != 0 && sample_round == round)
					histograms_by_priority[priority].add(double(now_ns() - issued_ns));

				joblet->dispatch();

				rings[producer].give_back(joblet);
				++result.num_removed;
			}
		} while (bench_clock_t::now() < deadline);

		return result;
	}

	// Register producer counts: 1, 2, 4, 8, 16, 24 below max_producers, plus max_producers itself.
	// This sweep matches the consumer counts in bm_scaling_stream.
	inline void register_mpsc_sweep(benchmark::internal::Benchmark* bench)
	{
		const int64_t max_producers = std::max(int64_t(num_performance_cores()) - 1, int64_t(1));

		// Mix 0 is uniform normal priority (control); mix 1 is the realistic mix.
		for (int64_t mix_index : { int64_t(0), int64_t(1) })
		{
			for (int64_t num_producers : { int64_t(1), int64_t(2), int64_t(4), int64_t(8), int64_t(16), int64_t(24) })
			{
				if (num_producers < max_producers)
					bench->Args({ num_producers, mix_index });
			}

			bench->Args({ max_producers, mix_index });
		}

		bench->ArgNames({ "producers", "mix" });
		bench->UseManualTime();
	}

	// Report combined latency plus the realtime and low tails. Omit priorities with no samples so
	// they do not report 0.
	inline void report_mpsc_latency(benchmark::State& state, const latency_histogram_t* histograms_by_priority,
		latency_histogram_t& all_samples)
	{
		for (uint32_t priority = 0; priority < k_num_priorities; ++priority)
			all_samples.merge(histograms_by_priority[priority]);

		all_samples.report(state);

		const latency_histogram_t& realtime = histograms_by_priority[uint32_t(joblet_priority_t::realtime)];
		if (realtime.count() != 0)
		{
			state.counters["realtime_p50_ns"] = realtime.percentile(0.50);
			state.counters["realtime_p99_ns"] = realtime.percentile(0.99);
		}

		const latency_histogram_t& low = histograms_by_priority[uint32_t(joblet_priority_t::low)];
		if (low.count() != 0)
		{
			state.counters["low_p50_ns"] = low.percentile(0.50);
			state.counters["low_p99_ns"] = low.percentile(0.99);
		}
	}
}
