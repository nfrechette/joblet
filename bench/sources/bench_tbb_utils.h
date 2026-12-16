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

// This header supports the oneTBB comparison benchmarks and compiles out when
// JOBLET_BENCH_COMPARE_TBB is not defined. It stays separate from bench_utils.h so the rest of
// the suite builds without the oneTBB submodule.
#if defined(JOBLET_BENCH_COMPARE_TBB)

#include "bench_utils.h"

#include <oneapi/tbb/concurrent_queue.h>
#include <oneapi/tbb/global_control.h>
#include <oneapi/tbb/task_arena.h>
#include <oneapi/tbb/task_scheduler_observer.h>

#include <bit>
#include <cassert>
#include <cstdint>
#include <memory>
#include <vector>

namespace joblet_bench
{
	//////////////////////////////////////////////////////////////////////////
	// Per-slot counters

	// Returns the arena slot index of the current TBB task. Inside a task, this index is valid for
	// an array sized to the arena concurrency. We use this index for per-thread counts because
	// worker_team_t indices do not identify which TBB thread runs a task.
	inline uint32_t slot_index()
	{
		const int index = tbb::this_task_arena::current_thread_index();
		return index > 0 ? uint32_t(index) : 0;
	}

	// Copies per-slot counts into a plain vector for coefficient_of_variation.
	inline std::vector<uint64_t> ops_by_slot(const padded_counter_t* counters, uint32_t num_counters)
	{
		std::vector<uint64_t> values(num_counters, 0);

		for (uint32_t index = 0; index < num_counters; ++index)
			values[index] = counters[index].value.load(std::memory_order_relaxed);

		return values;
	}

	//////////////////////////////////////////////////////////////////////////
	// The oneTBB market

	// Raises the oneTBB market parallelism limit to performance cores plus one.
	//
	// By default, oneTBB creates hardware_concurrency() - 1 workers because it assumes the arena
	// creator also runs tasks. In the steal benchmark, the producer holds a slot and never runs
	// tasks, so the arena needs one worker per consumer plus the producer slot. Without this raise,
	// the widest sweep runs short of one worker or stalls the producer.
	//
	// We create global_control once per process because oneTBB applies the minimum active limit.
	// Oversubscription by one thread causes less distortion than the loss of a consumer at high counts.
	inline void ensure_tbb_market()
	{
		static const tbb::global_control control(
			tbb::global_control::max_allowed_parallelism, size_t(num_performance_cores()) + 1);

		(void)&control;
	}

	//////////////////////////////////////////////////////////////////////////
	// Thread quality of service

	// Sets the benchmark thread QoS class on every worker thread that oneTBB creates.
	//
	// worker_team_t requests QOS_CLASS_USER_INTERACTIVE to bias threads onto performance cores, and
	// sweeps stop at hw.perflevel0.logicalcpu. Without this observer, oneTBB workers use the default
	// QoS class and can run on efficiency cores, which skews the task arm. on_scheduler_entry runs
	// on the worker thread itself, which pthread_set_qos_class_self_np requires.
	class tbb_qos_observer_t : public tbb::task_scheduler_observer
	{
	public:
		explicit tbb_qos_observer_t(tbb::task_arena& arena)
			: tbb::task_scheduler_observer(arena)
		{
			observe(true);
		}

		~tbb_qos_observer_t() override
		{
			observe(false);
		}

		void on_scheduler_entry(bool /*is_worker*/) override
		{
			set_bench_thread_qos();
		}
	};

	//////////////////////////////////////////////////////////////////////////
	// Queue scheduler adapter

	// Adapts a queue policy to the drain-loop Policy interface in bench_graph_workload.h, in the
	// same shape as joblet_scheduler_t. Each worker constructs a local instance per round.
	//
	// This adapter lives here so bench_tbb_graph.cpp and bench_counters.cpp share one traversal path.
	template<typename QueueT>
	struct queue_scheduler_t
	{
		QueueT& queue;
		uint32_t thread_index;

		joblet_t* try_acquire() { return queue.try_pop(thread_index); }
		void publish(joblet_t& joblet, joblet_priority_t priority) { queue.push(thread_index, priority, &joblet); }

		// Loops over individual pushes because none of the queue policies offer a native batch push.
		// Present to satisfy the Policy interface; bm_tbb_q_fork_join uses the unbatched path.
		void publish_batch(joblet_t* const* joblets, uint32_t count, joblet_priority_t priority)
		{
			for (uint32_t index = 0; index < count; ++index)
				queue.push(thread_index, priority, joblets[index]);
		}
	};

	//////////////////////////////////////////////////////////////////////////
	// Queue policies
	//
	// Four queue-based scheduler policies that expose the same push and try_pop interface so the
	// benchmarks in bench_tbb_queue.cpp instantiate once per policy.
	//
	// Only shared_queue_t is a standard oneTBB pattern. The other three add one feature per step:
	//  - shared_queue_t -> per_thread_queue_t adds per-thread locality (linear scan fallback).
	//  - per_thread_queue_t -> per_priority_queue_t adds four strict priority levels.
	//  - per_priority_queue_t -> masked_priority_queue_t adds a bit mask index over the queues.
	//
	// oneTBB has no per-task priority, so the last two policies measure the cost to build that
	// feature on top of tbb::concurrent_queue. All four store joblet_t* pointers without
	// dereference so benchmarks can pass any joblet type and cast on pop.

	// Single queue shared by all threads, as measured by Work Contracts' bench_adapter<algorithm::tbb>.
	// Every push and pop hits the same cache lines, so this policy is the no-locality baseline.
	class shared_queue_t
	{
	public:
		static const char* name() { return "shared"; }

		// Parameters satisfy the common queue policy constructor interface.
		shared_queue_t(uint32_t /*num_threads*/, uint32_t /*num_queues*/)
		{
		}

		void push(uint32_t /*thread_index*/, joblet_priority_t /*priority*/, joblet_t* joblet)
		{
			m_queue.push(joblet);
		}

		joblet_t* try_pop(uint32_t /*thread_index*/)
		{
			joblet_t* joblet = nullptr;
			return m_queue.try_pop(joblet) ? joblet : nullptr;
		}

	private:
		tbb::concurrent_queue<joblet_t*> m_queue;
	};

	// Isolates each queue on its own cache line to prevent cache-line contention between adjacent
	// queues. tbb::concurrent_queue separates its own head and tail internally, but not adjacent
	// instances.
	struct alignas(k_false_sharing_size) padded_queue_t
	{
		tbb::concurrent_queue<joblet_t*> value;
	};

	// One queue per thread with a circular linear scan fallback.
	//
	// Each thread tries its home queue first and scans other queues only on a miss. Unlike joblet's
	// O(1) root mask lookup, an empty scan visits all queues in O(queues) time and touches every
	// other thread's cache line. num_queues is separate from num_threads so bm_tbb_q_scaling_aliased
	// can map multiple threads onto fewer queues.
	class per_thread_queue_t
	{
	public:
		static const char* name() { return "per_thread"; }

		per_thread_queue_t(uint32_t /*num_threads*/, uint32_t num_queues)
			: m_queues(new padded_queue_t[num_queues])
			, m_num_queues(num_queues)
		{
		}

		void push(uint32_t thread_index, joblet_priority_t /*priority*/, joblet_t* joblet)
		{
			m_queues[thread_index % m_num_queues].value.push(joblet);
		}

		joblet_t* try_pop(uint32_t thread_index)
		{
			const uint32_t home = thread_index % m_num_queues;

			joblet_t* joblet = nullptr;

			for (uint32_t offset = 0; offset < m_num_queues; ++offset)
			{
				uint32_t index = home + offset;
				if (index >= m_num_queues)
					index -= m_num_queues;

				if (m_queues[index].value.try_pop(joblet))
					return joblet;
			}

			return nullptr;
		}

	private:
		std::unique_ptr<padded_queue_t[]> m_queues;
		uint32_t m_num_queues = 0;
	};

	// One queue per thread per priority, scanned in strict priority order.
	//
	// The outer loop walks priorities from highest to lowest across all queues, as joblet does. A
	// scan that checks local queues at lower priorities first would trade strict priority for
	// locality and break the comparison. Each priority multiplies the empty scan cost by the number
	// of queues, rather than one mask load per priority as in joblet.
	class per_priority_queue_t
	{
	public:
		static const char* name() { return "per_priority"; }

		per_priority_queue_t(uint32_t /*num_threads*/, uint32_t num_queues)
			: m_queues(new padded_queue_t[size_t(num_queues) * k_num_priorities])
			, m_num_queues(num_queues)
		{
		}

		void push(uint32_t thread_index, joblet_priority_t priority, joblet_t* joblet)
		{
			queue(thread_index % m_num_queues, priority).push(joblet);
		}

		joblet_t* try_pop(uint32_t thread_index)
		{
			const uint32_t home = thread_index % m_num_queues;

			joblet_t* joblet = nullptr;

			// realtime is 0 and low is 3, so ascending order checks highest priority first.
			for (uint32_t priority = 0; priority < k_num_priorities; ++priority)
			{
				for (uint32_t offset = 0; offset < m_num_queues; ++offset)
				{
					uint32_t index = home + offset;
					if (index >= m_num_queues)
						index -= m_num_queues;

					if (queue(index, joblet_priority_t(priority)).try_pop(joblet))
						return joblet;
				}
			}

			return nullptr;
		}

	private:
		tbb::concurrent_queue<joblet_t*>& queue(uint32_t queue_index, joblet_priority_t priority)
		{
			// Priority-major layout keeps all queues for one priority contiguous for the scan order.
			const size_t index = (size_t(priority) * m_num_queues) + queue_index;
			return m_queues[index].value;
		}

		std::unique_ptr<padded_queue_t[]> m_queues;
		uint32_t m_num_queues = 0;
	};

	// One cache line per priority mask, as in root_work_mask_t.
	// Separate cache lines ensure that a push at one priority does not invalidate reads at other
	// priorities.
	struct alignas(k_false_sharing_size) padded_work_mask_t
	{
		std::atomic<uint64_t> value = { 0 };
	};

	// Returns the lowest set bit at or above a lane, or wraps to the lowest set bit in mask.
	// Duplicated from joblet/impl/joblet_bias.h to keep this comparison arm independent of internal
	// library headers.
	inline uint64_t scan_queue_bit_from(uint64_t mask, uint64_t at_or_above_lane_mask)
	{
		assert(mask != 0);

		const uint64_t at_or_above = mask & at_or_above_lane_mask;
		const uint64_t candidate = at_or_above != 0 ? at_or_above : mask;

		return candidate & -candidate;
	}

	// One queue per thread per priority with a per-priority bit mask index over the queues.
	//
	// This policy adds the mask index to per_priority_queue_t to isolate the effect of the index
	// from FIFO cost.
	//
	// Mask invariant: a set bit may be stale, but a cleared bit never hides published work.
	//  - push() publishes the joblet first, then increments the per-queue depth counter, and sets
	//    the mask bit only on the 0 -> 1 transition.
	//  - clear_mask_bit() clears the bit with an unconditional RMW, re-reads the depth counter, and
	//    restores the bit with an unconditional RMW if the count is non-zero. Neither RMW may be
	//    guarded by a separate mask load, or a concurrent clear can leave the bit clear over work.
	//
	// We use one bit per queue rather than one bit per priority because the per-queue mask skips
	// both empty priorities (work_mask == 0) and empty queues at live priorities.
	//
	// The per-queue depth counter avoids a shared mask RMW on every push, which otherwise degrades
	// local throughput as thread count increases. Like joblet's leaf mask cascade, only the 0 -> 1
	// transition writes the shared mask. The depth counter also gives clear_mask_bit() an exact
	// re-check instead of approximate queue empty().
	class masked_priority_queue_t
	{
	public:
		static const char* name() { return "masked"; }

		masked_priority_queue_t(uint32_t /*num_threads*/, uint32_t num_queues)
			: m_queues(new padded_queue_t[size_t(num_queues) * k_num_priorities])
			, m_depths(new padded_counter_t[size_t(num_queues) * k_num_priorities])
			, m_num_queues(num_queues)
		{
			// One 64-bit mask word holds one bit per queue, which caps this policy at 64 queues.
			assert(num_queues <= 64);
		}

		void push(uint32_t thread_index, joblet_priority_t priority, joblet_t* joblet)
		{
			const uint32_t home = thread_index % m_num_queues;

			// Publish the joblet before the count so a reader that sees the bit finds the item.
			queue(home, priority).push(joblet);

			// Only the 0 -> 1 transition writes the shared mask. The RMW return value stays in the
			// counter's modification order and avoids the store-buffer race of a separate mask load.
			if (depth(home, priority).value.fetch_add(1, std::memory_order_acq_rel) == 0)
				m_masks[uint32_t(priority)].value.fetch_or(1ULL << home, std::memory_order_release);
		}

		joblet_t* try_pop(uint32_t thread_index)
		{
			const uint32_t home = thread_index % m_num_queues;
			const uint64_t home_bit = 1ULL << home;

			// Start the scan at the home index and wrap, as in per_thread_queue_t, so thieves do
			// not all target queue 0.
			const uint64_t lane_mask = ~0ULL << home;

			joblet_t* joblet = nullptr;

			// realtime is 0 and low is 3, so ascending order checks highest priority first.
			for (uint32_t priority = 0; priority < k_num_priorities; ++priority)
			{
				// Check the home queue before the mask so local hits avoid the shared mask cache line.
				if (queue(home, joblet_priority_t(priority)).try_pop(joblet))
				{
					depth(home, joblet_priority_t(priority)).value.fetch_sub(1, std::memory_order_acq_rel);
					return joblet;
				}

				uint64_t work_mask = m_masks[priority].value.load(std::memory_order_acquire);

				// Clear a stale home bit. A load guard before a clear is safe because a skipped clear
				// only leaves a stale set bit, whereas a skipped repair would lose work.
				if ((work_mask & home_bit) != 0)
					clear_mask_bit(priority, home);

				// Skip the priority if no other queue has its bit set.
				work_mask &= ~home_bit;

				while (work_mask != 0)
				{
					const uint64_t bit = scan_queue_bit_from(work_mask, lane_mask);
					const uint32_t index = uint32_t(std::countr_zero(bit));

					if (queue(index, joblet_priority_t(priority)).try_pop(joblet))
					{
						depth(index, joblet_priority_t(priority)).value.fetch_sub(1, std::memory_order_acq_rel);
						return joblet;
					}

					// Clear the bit after an empty pop and continue through the other bits in this
					// snapshot before lower priorities.
					clear_mask_bit(priority, index);
					work_mask &= ~bit;
				}
			}

			return nullptr;
		}

	private:
		// Clears a queue bit and restores it if a concurrent push incremented depth.
		//
		// Both mask writes are unconditional RMWs, and the re-check reads depth rather than the mask.
		// Because all mask writes are RMWs, they form one release sequence. The acquire on fetch_and
		// synchronizes with any prior push fetch_or, which orders that push's depth increment before
		// the depth load below. If fetch_and lands before fetch_or, the push sets the bit itself.
		void clear_mask_bit(uint32_t priority, uint32_t queue_index)
		{
			const uint64_t bit = 1ULL << queue_index;

			m_masks[priority].value.fetch_and(~bit, std::memory_order_acq_rel);

			if (depth(queue_index, joblet_priority_t(priority)).value.load(std::memory_order_acquire) != 0)
				m_masks[priority].value.fetch_or(bit, std::memory_order_release);
		}

		tbb::concurrent_queue<joblet_t*>& queue(uint32_t queue_index, joblet_priority_t priority)
		{
			// Priority-major layout keeps all queues for one priority contiguous.
			const size_t index = (size_t(priority) * m_num_queues) + queue_index;
			return m_queues[index].value;
		}

		// Stored on its own cache line per queue per priority so padded_queue_t stays unchanged for
		// policies that do not track depth.
		padded_counter_t& depth(uint32_t queue_index, joblet_priority_t priority)
		{
			const size_t index = (size_t(priority) * m_num_queues) + queue_index;
			return m_depths[index];
		}

		std::unique_ptr<padded_queue_t[]> m_queues;
		std::unique_ptr<padded_counter_t[]> m_depths;
		padded_work_mask_t m_masks[k_num_priorities];
		uint32_t m_num_queues = 0;
	};
}

#endif	// JOBLET_BENCH_COMPARE_TBB
