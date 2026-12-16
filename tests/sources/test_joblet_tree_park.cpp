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

#include "catch2.impl.h"
#include "test_utils.h"

#include <joblet/joblet_tree.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

using namespace joblet;
using namespace joblet_test;

// Verifies the worker-park contract described under "A miss is owed to a call in flight" in
// docs/details/miss_and_parking_guarantee.md.
// try_remove is best effort, so a worker's final probe before sleep can miss work.
// An event count remains safe only if every miss overlaps an in-flight call on an awake thread.
// An unowned miss strands work until the next add; these tests check for that failure.

namespace
{
	// Each job spawns a child during dispatch until num_generations reaches zero.
	// This exercises worker-to-worker adds that race with removals on the same subtree.
	struct park_job_t : joblet_t
	{
		uint32_t num_generations = 0;
		uint32_t priority = 0;
	};

	// Event count with an explicit list of parked workers instead of one shared condition variable.
	// The explicit list makes strand detection exact: a worker in m_sleepers has no pending wake.
	class event_count_t
	{
	public:
		explicit event_count_t(uint32_t num_workers)
			: m_slots(num_workers)
		{
			m_sleepers.reserve(num_workers);
		}

		// Call after add returns.
		// The seq_cst fence orders the waiter-count load after the add publish against prepare_wait.
		void notify_after_add()
		{
			std::atomic_thread_fence(std::memory_order_seq_cst);

			if (m_num_waiters.load(std::memory_order_relaxed) == 0)
				return;

			std::lock_guard<std::mutex> lock(m_mutex);

			m_generation.store(m_generation.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
			wake_one_locked();
		}

		// Announce wait intent before the final try_remove probe.
		// Call cancel_wait if the probe succeeds, or commit_wait if it returns nullptr.
		uint64_t prepare_wait()
		{
			m_num_waiters.fetch_add(1, std::memory_order_seq_cst);
			const uint64_t seen_generation = m_generation.load(std::memory_order_relaxed);

			// On AArch64, try_remove loads with ldapr, which can pass an earlier release store.
			// This seq_cst fence prevents the probe from moving ahead of the waiter-count increment.
			std::atomic_thread_fence(std::memory_order_seq_cst);

			return seen_generation;
		}

		void cancel_wait()
		{
			m_num_waiters.fetch_sub(1, std::memory_order_relaxed);
		}

		// Parks the worker unless a wake arrived after prepare_wait. Returns false after stop().
		bool commit_wait(uint32_t worker_index, uint64_t seen_generation)
		{
			bool is_running = true;

			{
				std::unique_lock<std::mutex> lock(m_mutex);

				if (!m_is_stopped && m_generation.load(std::memory_order_relaxed) == seen_generation)
				{
					slot_t& slot = m_slots[worker_index];
					slot.is_woken = false;
					m_sleepers.push_back(worker_index);

					slot.condition.wait(lock, [&slot] { return slot.is_woken; });
				}

				is_running = !m_is_stopped;
			}

			m_num_waiters.fetch_sub(1, std::memory_order_relaxed);
			return is_running;
		}

		// Returns true when every worker is parked with no pending wake.
		// If the producer is also idle, any joblet still in the tree is stranded.
		bool every_worker_sleeps()
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			return m_sleepers.size() == m_slots.size();
		}

		void stop()
		{
			std::lock_guard<std::mutex> lock(m_mutex);

			m_is_stopped = true;

			while (!m_sleepers.empty())
				wake_one_locked();
		}

	private:
		struct slot_t
		{
			std::condition_variable condition;
			bool is_woken = false;
		};

		void wake_one_locked()
		{
			if (m_sleepers.empty())
				return;

			slot_t& slot = m_slots[m_sleepers.back()];
			m_sleepers.pop_back();

			slot.is_woken = true;
			slot.condition.notify_one();
		}

		std::mutex m_mutex;
		std::vector<slot_t> m_slots;

		// Guarded by m_mutex.
		std::vector<uint32_t> m_sleepers;
		bool m_is_stopped = false;

		// Written under m_mutex; read lock-free in prepare_wait.
		std::atomic<uint64_t> m_generation{ 0 };

		std::atomic<uint32_t> m_num_waiters{ 0 };
	};
}

// Deterministic half of the no-miss guarantee: with no concurrent call, try_remove must never miss work.
// Multiple contexts share subtrees to create stale bits from deferred clears across all four priorities.
// Population waves also exceed capacity so try_remove must find spilled joblets.
// A local drain that returns nullptr instead of falling through to the root scan fails every run.
TEST_CASE("tree misses no work when no other call runs", "[joblet_tree][unit]")
{
	static constexpr uint32_t k_num_subtrees = 4;
	static constexpr uint32_t k_num_contexts = 9;
	static constexpr uint32_t k_capacity = k_num_subtrees * k_num_joblets_per_subtree;
	static constexpr uint32_t k_num_steps = 400000;

	tree_t tree(k_num_subtrees);

	std::vector<thread_context_t> contexts(k_num_contexts);
	for (uint32_t context_index = 0; context_index < k_num_contexts; ++context_index)
		REQUIRE(contexts[context_index].initialize(tree, context_index));

	// Each joblet lives either in free_joblets or in the tree, so num_in_tree is exact.
	std::vector<joblet_t> joblets(k_capacity + k_capacity / 4);
	std::vector<joblet_t*> free_joblets;
	free_joblets.reserve(joblets.size());

	for (joblet_t& joblet : joblets)
		free_joblets.push_back(&joblet);

	std::mt19937 random(1);
	uint32_t num_in_tree = 0;
	uint32_t num_missed = 0;
	uint32_t first_missed_step = 0;

	// Oscillate population in waves to cross empty, leaf boundaries, and total capacity in both directions.
	bool is_filling = true;
	uint32_t target = 1;

	for (uint32_t step = 0; step < k_num_steps; ++step)
	{
		if (num_in_tree >= target)
			is_filling = false;
		else if (num_in_tree == 0)
		{
			is_filling = true;
			const uint32_t wave = random() % 8;
			target = wave == 0 ? uint32_t(joblets.size()) : (wave < 4 ? 1 + random() % 64 : 1 + random() % 2048);
		}

		thread_context_t& context = contexts[random() % k_num_contexts];
		const bool do_add = is_filling ? (random() % 4) != 0 : (random() % 4) == 0;

		if (do_add && !free_joblets.empty())
		{
			joblet_t* joblet = free_joblets.back();
			free_joblets.pop_back();

			tree.add(context, *joblet, random() % k_num_priorities);
			++num_in_tree;
			continue;
		}

		joblet_t* joblet = tree.try_remove(context);

		if (joblet != nullptr)
		{
			free_joblets.push_back(joblet);
			--num_in_tree;
		}
		else if (num_in_tree != 0)
		{
			if (num_missed == 0)
				first_missed_step = step;

			++num_missed;
		}
	}

	INFO("first miss at step " << first_missed_step);
	CHECK(num_missed == 0);

	while (num_in_tree != 0)
	{
		bool removed_any = false;

		for (thread_context_t& context : contexts)
		{
			while (tree.try_remove(context) != nullptr)
			{
				--num_in_tree;
				removed_any = true;
			}
		}

		if (!removed_any)
			break;
	}

	CHECK(num_in_tree == 0);

	for (thread_context_t& context : contexts)
		context.flush();
}

// Concurrent regression test for lost wakes when workers park on an event count.
// The producer submits bursts of work and waits for each burst to finish before starting the next.
// Each burst ends with all workers about to sleep, which exposes any unowned miss.
//
// Strand detection is exact and does not rely on a timeout.
// When every worker sits in m_sleepers with no pending wake and the producer waits, no thread can act.
// Each worker adds its child and notifies before it increments num_dispatched, so a low count proves a strand.
//
// Small worker counts (1 to 3) are the critical cases because large pools almost always have a sleeper to wake.
// The oversubscribed count forces threads to share subtrees and preempt inside tree calls.
// Child adds race adds and removals on one subtree, and overflow bursts exercise spills.
// No heartbeat calls boost_n because a boost thread must notify after each boost that raises work.
//
// On M1, this test catches missing fences reliably (10 of 10 runs without the add-side fence).
// Narrower nanosecond windows are covered deterministically above and by the oversubscription stress test.
TEST_CASE("tree strands no work under parked workers", "[joblet_tree][unit]")
{
	static constexpr uint32_t k_num_subtrees = 4;

	// Park after a single miss instead of 32 retries so every miss enters the park protocol immediately.
	static constexpr uint32_t k_num_retries_before_parking = 1;

	static constexpr uint32_t k_num_generations = 2;
	static constexpr uint32_t k_num_bursts = 600;
	static constexpr uint32_t k_max_small_burst = 8;

	// Every 300th burst exceeds tree capacity to trigger spills.
	static constexpr uint32_t k_overflow_burst_period = 300;
	static constexpr uint32_t k_overflow_burst = (k_num_subtrees * k_num_joblets_per_subtree * 5) / 4;

	// Fallback deadline for a livelock or hung worker that never enters m_sleepers.
	static constexpr std::chrono::seconds k_hang_timeout{ 30 };

	uint32_t num_oversubscribed = std::thread::hardware_concurrency() * 2;
	if (num_oversubscribed == 0)
		num_oversubscribed = 8;

	const uint32_t worker_counts[] = { 1, 2, 3, num_oversubscribed };

	uint32_t num_stranded = 0;
	uint32_t failed_num_workers = 0;
	uint32_t first_failed_burst = 0;
	bool has_hung = false;

	for (uint32_t config_index = 0; config_index < 4 && num_stranded == 0 && !has_hung; ++config_index)
	{
		const uint32_t num_workers = worker_counts[config_index];

		// Precompute burst sizes so the pool allocates exact storage and never reuses a live joblet.
		std::mt19937 random(config_index);
		std::uniform_int_distribution<uint32_t> small_burst(1, k_max_small_burst);

		std::vector<uint32_t> bursts(k_num_bursts);
		uint64_t num_joblets = 0;

		for (uint32_t burst_index = 0; burst_index < k_num_bursts; ++burst_index)
		{
			bursts[burst_index] = (burst_index % k_overflow_burst_period) == k_overflow_burst_period - 1 ? k_overflow_burst : small_burst(random);
			num_joblets += uint64_t(bursts[burst_index]) * (k_num_generations + 1);
		}

		std::vector<park_job_t> pool(num_joblets);
		std::atomic<uint64_t> next_joblet{ 0 };
		std::atomic<uint64_t> num_dispatched{ 0 };

		tree_t tree(k_num_subtrees);
		event_count_t event_count(num_workers);

		const auto dispatch = [&](thread_context_t& context, park_job_t& job)
		{
			if (job.num_generations != 0)
			{
				park_job_t& child = pool[next_joblet.fetch_add(1, std::memory_order_relaxed)];
				child.num_generations = job.num_generations - 1;
				child.priority = (job.priority + 1) % k_num_priorities;

				tree.add(context, child, child.priority);
				event_count.notify_after_add();
			}

			// Increment last so a short count when all workers sleep proves work remains in the tree.
			num_dispatched.fetch_add(1, std::memory_order_release);
		};

		std::vector<std::thread> workers;
		workers.reserve(num_workers);

		for (uint32_t worker_index = 0; worker_index < num_workers; ++worker_index)
		{
			workers.emplace_back([&, worker_index]()
			{
				thread_context_t context(tree);
				uint32_t num_misses = 0;

				while (true)
				{
					if (joblet_t* joblet = tree.try_remove(context))
					{
						num_misses = 0;
						dispatch(context, *static_cast<park_job_t*>(joblet));
						continue;
					}

					if (++num_misses < k_num_retries_before_parking)
						continue;

					num_misses = 0;

					const uint64_t seen_generation = event_count.prepare_wait();

					if (joblet_t* joblet = tree.try_remove(context))
					{
						event_count.cancel_wait();
						dispatch(context, *static_cast<park_job_t*>(joblet));
						continue;
					}

					if (!event_count.commit_wait(worker_index, seen_generation))
						break;
				}
			});
		}

		thread_context_t producer_context(tree);
		uint64_t num_expected = 0;

		for (uint32_t burst_index = 0; burst_index < k_num_bursts && num_stranded == 0 && !has_hung; ++burst_index)
		{
			for (uint32_t index = 0; index < bursts[burst_index]; ++index)
			{
				park_job_t& job = pool[next_joblet.fetch_add(1, std::memory_order_relaxed)];
				job.num_generations = k_num_generations;
				job.priority = index % k_num_priorities;

				tree.add(producer_context, job, job.priority);
				event_count.notify_after_add();
			}

			num_expected += uint64_t(bursts[burst_index]) * (k_num_generations + 1);

			const auto hang_deadline = std::chrono::steady_clock::now() + k_hang_timeout;
			uint32_t num_polls = 0;

			while (num_dispatched.load(std::memory_order_acquire) != num_expected)
			{
				// Check num_dispatched after every_worker_sleeps because no worker can advance the count once all sleep.
				if (event_count.every_worker_sleeps() && num_dispatched.load(std::memory_order_acquire) != num_expected)
				{
					num_stranded = uint32_t(num_expected - num_dispatched.load(std::memory_order_acquire));
					failed_num_workers = num_workers;
					first_failed_burst = burst_index;
					break;
				}

				if ((++num_polls % 1024) == 0 && std::chrono::steady_clock::now() >= hang_deadline)
				{
					has_hung = true;
					break;
				}

				// Yield only under oversubscription so small worker counts see tight burst-to-sleep races.
				if (num_workers >= num_oversubscribed)
					std::this_thread::yield();
			}
		}

		event_count.stop();

		for (std::thread& worker : workers)
			worker.join();

		// Drain any stranded joblets after workers join because the tree destructor requires an empty tree.
		while (tree.try_remove(producer_context) != nullptr)
			;

		CHECK(tree.get_stats().num_total_joblets == 0);

		producer_context.flush();
	}

	INFO(failed_num_workers << " workers, burst " << first_failed_burst);
	CHECK(!has_hung);
	CHECK(num_stranded == 0);
}
