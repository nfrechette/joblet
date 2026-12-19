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

// This file instantiates idle_tree_t locally, so it needs the full tree implementation.
#define JOBLET_EXTERN_TEMPLATE_IMPL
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

// Tests for the k_idle_wake setting. The tree keeps one bit per subtree that has no awake worker,
// and both add overloads return that mask. The policy keeps one awake worker per subtree, so a
// worker that leaves the scheduler must hand its subtree over.
//
// idle_settings_t derives from test_settings_t so every build variant tests k_idle_wake alongside
// its own setting flips.

namespace
{
	struct idle_settings_t : test_settings_t
	{
		static constexpr bool k_idle_wake = true;
	};

	using idle_tree_t = joblet_tree_t<4, idle_settings_t>;
	using idle_context_t = idle_tree_t::thread_context_t;

	struct idle_job_t : joblet_t
	{
		uint32_t num_generations = 0;
		uint32_t priority = 0;
	};

	// Caller-side wait queue for the idle mask. Each subtree has a list of sleepers and a token
	// count for claims that arrive before a worker sleeps. One mutex guards both, so a wake
	// either unblocks a sleeper or stores a token atomically with the sleep check.
	class idle_wait_t
	{
	public:
		idle_wait_t(uint32_t num_workers, uint32_t num_subtrees)
			: m_slots(num_workers)
			, m_sleepers(num_subtrees)
			, m_num_tokens(num_subtrees, 0)
			, m_num_workers(num_workers)
		{
		}

		// Claims one idle subtree from the mask that add returned and wakes it.
		void wake_after_add(idle_tree_t& tree, joblet_idle_mask_t idle_mask)
		{
			if (idle_mask == 0)
				return;

			const uint32_t subtree_index = tree.claim_idle_worker(idle_mask);

			if (subtree_index == idle_tree_t::k_no_idle_worker)
				return;	// Other producers claimed every subtree in idle_mask.

			wake_subtree(subtree_index);
		}

		// Wakes one sleeper on subtree_index, or records a wake token if no worker sleeps yet.
		void wake_subtree(uint32_t subtree_index)
		{
			std::lock_guard<std::mutex> lock(m_mutex);

			std::vector<uint32_t>& sleepers = m_sleepers[subtree_index];

			if (sleepers.empty())
			{
				++m_num_tokens[subtree_index];
				return;
			}

			slot_t& slot = m_slots[sleepers.back()];
			sleepers.pop_back();
			--m_num_sleeping;

			slot.is_woken = true;
			slot.condition.notify_one();
		}

		// Parks the worker unless a wake token is available. Returns false once stop() runs.
		bool commit_wait(uint32_t worker_index, uint32_t subtree_index)
		{
			std::unique_lock<std::mutex> lock(m_mutex);

			if (m_is_stopped)
				return false;

			if (m_num_tokens[subtree_index] != 0)
			{
				--m_num_tokens[subtree_index];
				return true;
			}

			slot_t& slot = m_slots[worker_index];
			slot.is_woken = false;

			m_sleepers[subtree_index].push_back(worker_index);
			++m_num_sleeping;

			slot.condition.wait(lock, [this, &slot] { return slot.is_woken || m_is_stopped; });

			return !m_is_stopped;
		}

		// True when every worker sleeps with no wake in flight. While the producer is idle, any
		// work still in the tree is stranded.
		bool every_worker_sleeps()
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			return m_num_sleeping == m_num_workers;
		}

		void stop()
		{
			std::lock_guard<std::mutex> lock(m_mutex);

			m_is_stopped = true;

			for (slot_t& slot : m_slots)
				slot.condition.notify_all();

			for (std::vector<uint32_t>& sleepers : m_sleepers)
				sleepers.clear();

			m_num_sleeping = 0;
		}

	private:
		struct slot_t
		{
			std::condition_variable condition;
			bool is_woken = false;
		};

		std::mutex m_mutex;
		std::vector<slot_t> m_slots;

		// Guarded by m_mutex.
		std::vector<std::vector<uint32_t>> m_sleepers;
		std::vector<uint32_t> m_num_tokens;
		uint32_t m_num_sleeping = 0;
		uint32_t m_num_workers = 0;
		bool m_is_stopped = false;
	};

	// Worker loop that parks on the idle mask after num_retries_before_parking misses. Returns
	// when idle_wait stops.
	template<class dispatch_t>
	void run_idle_worker(idle_tree_t& tree, idle_context_t& context, idle_wait_t& idle_wait, uint32_t worker_index,
		uint32_t subtree_index, uint32_t num_retries_before_parking, const dispatch_t& dispatch)
	{
		uint32_t num_misses = 0;

		while (true)
		{
			if (joblet_t* joblet = tree.try_remove(context))
			{
				num_misses = 0;
				dispatch(context, joblet);
				continue;
			}

			if (++num_misses < num_retries_before_parking)
				continue;

			num_misses = 0;

			tree.announce_idle(context);

			if (joblet_t* joblet = tree.try_remove(context))
			{
				// Clear the idle bit because this worker took work. A false return means an add
				// claimed this subtree first and left a wake token for the next park.
				tree.cancel_idle(context);
				dispatch(context, joblet);
				continue;
			}

			// Read-only check after the final removal's clear windows have closed so a worker
			// cannot sleep while its own window hid work from another woken worker.
			if (tree.contains())
			{
				tree.cancel_idle(context);
				continue;
			}

			if (!idle_wait.commit_wait(worker_index, subtree_index))
				return;

			// Clear the idle bit on wakeup. A claim cleared it already, while a token or handover did not.
			tree.cancel_idle(context);
		}
	}
}

// Verifies the one-awake-worker-per-subtree policy. Two workers share subtree 0. While the first
// worker stays awake after it cancels idle, the next add returns 0 even though the second sleeps.
// Once both park, the next add reports subtree 0 and one claim consumes the bit.
TEST_CASE("idle mask wakes no second worker of a subtree that has one awake", "[joblet_tree][unit]")
{
	idle_tree_t tree(1);

	idle_context_t first_context(tree, 0);
	idle_context_t second_context(tree, 0);
	idle_context_t producer_context(tree, 0);

	idle_job_t jobs[3];

	// No worker sleeps yet, so add reports no idle subtree.
	CHECK(tree.add(producer_context, jobs[0], 0) == 0);

	tree.announce_idle(second_context);
	tree.announce_idle(first_context);

	// The first worker re-checks the tree after announce_idle, takes work, and cancels idle.
	CHECK(tree.try_remove(first_context) == &jobs[0]);
	CHECK(tree.cancel_idle(first_context));

	// The first worker is awake, so add does not wake the second worker.
	CHECK(tree.add(producer_context, jobs[1], 0) == 0);
	CHECK(tree.try_remove(first_context) == &jobs[1]);

	// Both workers now park, so subtree 0 has no awake worker.
	tree.announce_idle(first_context);

	const joblet_idle_mask_t idle_mask = tree.add(producer_context, jobs[2], 0);
	CHECK(idle_mask == 1);

	// One claim consumes subtree 0; a second claim on the same mask finds no idle worker.
	CHECK(tree.claim_idle_worker(idle_mask) == 0);
	CHECK(tree.claim_idle_worker(idle_mask) == idle_tree_t::k_no_idle_worker);

	// The claim already cleared the bit, so cancel_idle returns false to show a wake is in flight.
	CHECK(!tree.cancel_idle(second_context));

	CHECK(tree.try_remove(second_context) == &jobs[2]);
	CHECK(tree.get_stats().num_total_joblets == 0);

	first_context.flush();
	second_context.flush();
	producer_context.flush();
}

// Verifies the caller handover rule when a worker leaves the scheduler to wait. One subtree hosts
// two workers. A parent job adds a child and waits for it. Because the parent's worker cleared the
// idle bit when it woke, the child add returns 0 while the other worker sleeps. The parent worker
// must wake a sleeper on its subtree before it waits to avoid deadlock.
TEST_CASE("a worker that hands its subtree over before it waits lets the pool finish", "[joblet_tree][unit]")
{
	static constexpr uint32_t k_num_workers = 2;
	static constexpr uint32_t k_num_parents = 200;
	static constexpr std::chrono::seconds k_hang_timeout{ 30 };

	struct waiting_job_t : joblet_t
	{
		waiting_job_t* child = nullptr;
		std::atomic<bool> is_done{ false };
	};

	std::vector<waiting_job_t> parents(k_num_parents);
	std::vector<waiting_job_t> children(k_num_parents);

	idle_tree_t tree(1);
	idle_wait_t idle_wait(k_num_workers, 1);

	std::atomic<bool> has_hung{ false };
	std::atomic<uint32_t> num_parents_done{ 0 };

	const auto dispatch = [&](idle_context_t& context, joblet_t* joblet)
	{
		waiting_job_t& job = *static_cast<waiting_job_t*>(joblet);

		if (job.child != nullptr)
		{
			idle_wait.wake_after_add(tree, tree.add(context, *job.child, 0));

			// Hand over subtree 0 to a sleeper before this worker leaves the scheduler to wait.
			idle_wait.wake_subtree(0);

			const auto hang_deadline = std::chrono::steady_clock::now() + k_hang_timeout;

			while (!job.child->is_done.load(std::memory_order_acquire))
			{
				if (std::chrono::steady_clock::now() >= hang_deadline)
				{
					has_hung.store(true, std::memory_order_relaxed);
					break;
				}

				std::this_thread::yield();
			}

			num_parents_done.fetch_add(1, std::memory_order_release);
		}

		job.is_done.store(true, std::memory_order_release);
	};

	std::vector<std::thread> workers;

	for (uint32_t worker_index = 0; worker_index < k_num_workers; ++worker_index)
	{
		workers.emplace_back([&, worker_index]()
		{
			idle_context_t context(tree, 0);
			run_idle_worker(tree, context, idle_wait, worker_index, 0, 1, dispatch);
		});
	}

	idle_context_t producer_context(tree, 0);

	for (uint32_t parent_index = 0; parent_index < k_num_parents && !has_hung.load(std::memory_order_relaxed); ++parent_index)
	{
		parents[parent_index].child = &children[parent_index];
		idle_wait.wake_after_add(tree, tree.add(producer_context, parents[parent_index], 0));

		while (!parents[parent_index].is_done.load(std::memory_order_acquire) && !has_hung.load(std::memory_order_relaxed))
			std::this_thread::yield();
	}

	idle_wait.stop();

	for (std::thread& worker : workers)
		worker.join();

	while (tree.try_remove(producer_context) != nullptr)
		;

	producer_context.flush();

	CHECK(!has_hung.load());
	CHECK(num_parents_done.load() == k_num_parents);
}

// Stress test with parked workers on the idle mask and aliased subtrees. Counts above four share
// the four subtrees, and the last configuration runs twice as many workers as cores. No job waits
// on another, so no worker leaves the scheduler. Once every worker sleeps with the producer idle,
// any joblet still in the tree is stranded.
TEST_CASE("tree strands no work under workers parked on the idle mask", "[joblet_tree][unit]")
{
	static constexpr uint32_t k_num_subtrees = 4;
	static constexpr uint32_t k_num_retries_before_parking = 1;

	static constexpr uint32_t k_num_generations = 2;
	static constexpr uint32_t k_num_bursts = 600;
	static constexpr uint32_t k_max_small_burst = 8;

	static constexpr uint32_t k_overflow_burst_period = 300;
	static constexpr uint32_t k_overflow_burst = (k_num_subtrees * k_num_joblets_per_subtree * 5) / 4;

	static constexpr std::chrono::seconds k_hang_timeout{ 30 };

	uint32_t num_oversubscribed = std::thread::hardware_concurrency() * 2;
	if (num_oversubscribed == 0)
		num_oversubscribed = 8;

	const uint32_t worker_counts[] = { 1, 2, 3, 8, num_oversubscribed };

	uint32_t num_stranded = 0;
	uint32_t failed_num_workers = 0;
	uint32_t first_failed_burst = 0;
	bool has_hung = false;

	for (uint32_t config_index = 0; config_index < 5 && num_stranded == 0 && !has_hung; ++config_index)
	{
		const uint32_t num_workers = worker_counts[config_index];

		std::mt19937 random(config_index);
		std::uniform_int_distribution<uint32_t> small_burst(1, k_max_small_burst);

		std::vector<uint32_t> bursts(k_num_bursts);
		uint64_t num_joblets = 0;

		for (uint32_t burst_index = 0; burst_index < k_num_bursts; ++burst_index)
		{
			bursts[burst_index] = (burst_index % k_overflow_burst_period) == k_overflow_burst_period - 1 ? k_overflow_burst : small_burst(random);
			num_joblets += uint64_t(bursts[burst_index]) * (k_num_generations + 1);
		}

		std::vector<idle_job_t> pool(num_joblets);
		std::atomic<uint64_t> next_joblet{ 0 };
		std::atomic<uint64_t> num_dispatched{ 0 };

		idle_tree_t tree(k_num_subtrees);
		idle_wait_t idle_wait(num_workers, k_num_subtrees);

		const auto dispatch = [&](idle_context_t& context, joblet_t* joblet)
		{
			idle_job_t& job = *static_cast<idle_job_t*>(joblet);

			if (job.num_generations != 0)
			{
				idle_job_t& child = pool[next_joblet.fetch_add(1, std::memory_order_relaxed)];
				child.num_generations = job.num_generations - 1;
				child.priority = (job.priority + 1) % k_num_priorities;

				idle_wait.wake_after_add(tree, tree.add(context, child, child.priority));
			}

			// Increment after child add so num_dispatched < num_expected implies work still exists.
			num_dispatched.fetch_add(1, std::memory_order_release);
		};

		std::vector<std::thread> workers;
		workers.reserve(num_workers);

		for (uint32_t worker_index = 0; worker_index < num_workers; ++worker_index)
		{
			workers.emplace_back([&, worker_index]()
			{
				// Wrap worker_index modulo k_num_subtrees so more than four workers share subtrees.
				const uint32_t subtree_index = worker_index % k_num_subtrees;

				idle_context_t context(tree, subtree_index);
				run_idle_worker(tree, context, idle_wait, worker_index, subtree_index, k_num_retries_before_parking, dispatch);
			});
		}

		idle_context_t producer_context(tree);
		uint64_t num_expected = 0;

		for (uint32_t burst_index = 0; burst_index < k_num_bursts && num_stranded == 0 && !has_hung; ++burst_index)
		{
			for (uint32_t index = 0; index < bursts[burst_index]; ++index)
			{
				idle_job_t& job = pool[next_joblet.fetch_add(1, std::memory_order_relaxed)];
				job.num_generations = k_num_generations;
				job.priority = index % k_num_priorities;

				idle_wait.wake_after_add(tree, tree.add(producer_context, job, job.priority));
			}

			num_expected += uint64_t(bursts[burst_index]) * (k_num_generations + 1);

			const auto hang_deadline = std::chrono::steady_clock::now() + k_hang_timeout;
			uint32_t num_polls = 0;

			while (num_dispatched.load(std::memory_order_acquire) != num_expected)
			{
				// Re-read num_dispatched after every_worker_sleeps(): once all workers sleep, the count cannot change.
				if (idle_wait.every_worker_sleeps() && num_dispatched.load(std::memory_order_acquire) != num_expected)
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

				if (num_workers >= num_oversubscribed)
					std::this_thread::yield();
			}
		}

		idle_wait.stop();

		for (std::thread& worker : workers)
			worker.join();

		// Drain leftover work on failure so the tree destructor finds an empty tree.
		while (tree.try_remove(producer_context) != nullptr)
			;

		CHECK(tree.get_stats().num_total_joblets == 0);

		producer_context.flush();
	}

	INFO(failed_num_workers << " workers, burst " << first_failed_burst);
	CHECK(!has_hung);
	CHECK(num_stranded == 0);
}

// Covers every exit path of batch add: zero count, invalid context, cached entries, hint leaf,
// multi-leaf scan, partial scan into a full tree, and direct spill into a full tree.
TEST_CASE("batch add returns the idle mask on every exit", "[joblet_tree][unit]")
{
	idle_tree_t tree(1);

	idle_context_t worker_context(tree, 0);
	idle_context_t producer_context(tree, 0);

	std::vector<idle_job_t> jobs(k_num_joblets_per_subtree + 16);
	std::vector<joblet_t*> batch;
	batch.reserve(jobs.size());

	const auto make_batch = [&](size_t start, size_t count)
	{
		batch.clear();

		for (size_t index = 0; index < count; ++index)
			batch.push_back(&jobs[start + index]);
	};

	const auto drain_all = [&]()
	{
		while (tree.try_remove(worker_context) != nullptr)
			;
	};

	// Empty batch returns 0 even when a subtree waits; an unbound context traps.
	tree.announce_idle(worker_context);

	CHECK(tree.add(producer_context, nullptr, 0, 0) == 0);

#if JOBLET_TEST_CAN_FORK
	if constexpr (idle_settings_t::k_validate_context)
	{
		idle_context_t unbound_context;
		make_batch(0, 2);
		CHECK(terminates_with_trap([&]() { (void)tree.add(unbound_context, batch.data(), uint32_t(batch.size()), 0); }));
	}
#endif

	CHECK(tree.cancel_idle(worker_context));

	// Cached-entry exit: one single add fills the cache, and small batches spend from it.
	CHECK(tree.add(producer_context, jobs[0], 0) == 0);
	make_batch(1, 2);
	CHECK(tree.add(producer_context, batch.data(), uint32_t(batch.size()), 0) == 0);

	tree.announce_idle(worker_context);
	make_batch(3, 2);
	CHECK(tree.add(producer_context, batch.data(), uint32_t(batch.size()), 0) == 1);
	CHECK(tree.cancel_idle(worker_context));

	drain_all();
	producer_context.flush();
	worker_context.flush();

	// Hint-leaf exit: the cache is empty and the batch fits in one leaf.
	tree.announce_idle(worker_context);
	make_batch(0, 4);
	CHECK(tree.add(producer_context, batch.data(), uint32_t(batch.size()), 0) == 1);
	CHECK(tree.cancel_idle(worker_context));

	drain_all();
	producer_context.flush();
	worker_context.flush();

	// Multi-leaf exit: add_batch_to_full_leaf completes inside its leaf scan loop.
	tree.announce_idle(worker_context);
	make_batch(0, idle_tree_t::k_num_joblets_per_leaf_node + 4);
	CHECK(tree.add(producer_context, batch.data(), uint32_t(batch.size()), 0) == 1);
	CHECK(tree.cancel_idle(worker_context));

	drain_all();
	producer_context.flush();
	worker_context.flush();

	// Partial scan into a full tree: seats the last two entries and spills four more.
	make_batch(0, k_num_joblets_per_subtree - 2);
	CHECK(tree.add(producer_context, batch.data(), uint32_t(batch.size()), 0) == 0);
	producer_context.flush();

	tree.announce_idle(worker_context);
	make_batch(k_num_joblets_per_subtree - 2, 6);
	CHECK(tree.add(producer_context, batch.data(), uint32_t(batch.size()), 0) == 1);
	CHECK(tree.cancel_idle(worker_context));

	// Direct spill into a full tree: every joblet takes the add_to_full_tree path.
	tree.announce_idle(worker_context);
	make_batch(k_num_joblets_per_subtree + 4, 4);
	CHECK(tree.add(producer_context, batch.data(), uint32_t(batch.size()), 0) == 1);
	CHECK(tree.cancel_idle(worker_context));

	drain_all();
	CHECK(tree.get_stats().num_total_joblets == 0);

	producer_context.flush();
	worker_context.flush();
}

// Same exact stranded-work stress test as the single-add case. Both the producer and workers call
// batch add across small, multi-leaf, and overflow runs.
TEST_CASE("batch add strands no work under workers parked on the idle mask", "[joblet_tree][unit]")
{
	static constexpr uint32_t k_num_subtrees = 4;
	static constexpr uint32_t k_num_retries_before_parking = 1;

	static constexpr uint32_t k_num_children_per_job = 2;
	static constexpr uint32_t k_num_bursts = 300;
	static constexpr uint32_t k_max_small_burst = 8;
	static constexpr uint32_t k_multi_leaf_burst_period = 30;
	static constexpr uint32_t k_multi_leaf_burst = idle_tree_t::k_num_joblets_per_leaf_node + 32;

	static constexpr uint32_t k_overflow_burst_period = 150;
	static constexpr uint32_t k_overflow_burst = (k_num_subtrees * k_num_joblets_per_subtree * 5) / 4;

	static constexpr std::chrono::seconds k_hang_timeout{ 30 };

	uint32_t num_oversubscribed = std::thread::hardware_concurrency() * 2;
	if (num_oversubscribed == 0)
		num_oversubscribed = 8;

	const uint32_t worker_counts[] = { 1, 2, 3, 8, num_oversubscribed };

	uint32_t num_stranded = 0;
	uint32_t failed_num_workers = 0;
	uint32_t first_failed_burst = 0;
	bool has_hung = false;

	for (uint32_t config_index = 0; config_index < 5 && num_stranded == 0 && !has_hung; ++config_index)
	{
		const uint32_t num_workers = worker_counts[config_index];

		std::mt19937 random(config_index);
		std::uniform_int_distribution<uint32_t> small_burst(1, k_max_small_burst);

		std::vector<uint32_t> bursts(k_num_bursts);
		uint64_t num_joblets = 0;

		for (uint32_t burst_index = 0; burst_index < k_num_bursts; ++burst_index)
		{
			if ((burst_index % k_overflow_burst_period) == k_overflow_burst_period - 1)
				bursts[burst_index] = k_overflow_burst;
			else if ((burst_index % k_multi_leaf_burst_period) == k_multi_leaf_burst_period - 1)
				bursts[burst_index] = k_multi_leaf_burst;
			else
				bursts[burst_index] = small_burst(random);

			num_joblets += uint64_t(bursts[burst_index]) * (k_num_children_per_job + 1);
		}

		std::vector<idle_job_t> pool(num_joblets);
		std::atomic<uint64_t> next_joblet{ 0 };
		std::atomic<uint64_t> num_dispatched{ 0 };

		idle_tree_t tree(k_num_subtrees);
		idle_wait_t idle_wait(num_workers, k_num_subtrees);

		const auto dispatch = [&](idle_context_t& context, joblet_t* joblet)
		{
			idle_job_t& job = *static_cast<idle_job_t*>(joblet);

			if (job.num_generations != 0)
			{
				const uint64_t base = next_joblet.fetch_add(k_num_children_per_job, std::memory_order_relaxed);
				const uint32_t child_priority = (job.priority + 1) % k_num_priorities;
				joblet_t* children[k_num_children_per_job];

				for (uint32_t child_index = 0; child_index < k_num_children_per_job; ++child_index)
				{
					idle_job_t& child = pool[base + child_index];
					child.num_generations = 0;
					child.priority = child_priority;
					children[child_index] = &child;
				}

				idle_wait.wake_after_add(tree, tree.add(context, children, k_num_children_per_job, child_priority));
			}

			num_dispatched.fetch_add(1, std::memory_order_release);
		};

		std::vector<std::thread> workers;
		workers.reserve(num_workers);

		for (uint32_t worker_index = 0; worker_index < num_workers; ++worker_index)
		{
			workers.emplace_back([&, worker_index]()
			{
				const uint32_t subtree_index = worker_index % k_num_subtrees;

				idle_context_t context(tree, subtree_index);
				run_idle_worker(tree, context, idle_wait, worker_index, subtree_index, k_num_retries_before_parking, dispatch);
			});
		}

		idle_context_t producer_context(tree);
		std::vector<joblet_t*> batch;
		batch.reserve(k_overflow_burst);
		uint64_t num_expected = 0;

		for (uint32_t burst_index = 0; burst_index < k_num_bursts && num_stranded == 0 && !has_hung; ++burst_index)
		{
			const uint32_t burst_size = bursts[burst_index];
			const uint32_t priority = burst_index % k_num_priorities;
			const uint64_t base = next_joblet.fetch_add(burst_size, std::memory_order_relaxed);

			batch.clear();

			for (uint32_t index = 0; index < burst_size; ++index)
			{
				idle_job_t& job = pool[base + index];
				job.num_generations = 1;
				job.priority = priority;
				batch.push_back(&job);
			}

			idle_wait.wake_after_add(tree, tree.add(producer_context, batch.data(), burst_size, priority));

			num_expected += uint64_t(burst_size) * (k_num_children_per_job + 1);

			const auto hang_deadline = std::chrono::steady_clock::now() + k_hang_timeout;
			uint32_t num_polls = 0;

			while (num_dispatched.load(std::memory_order_acquire) != num_expected)
			{
				if (idle_wait.every_worker_sleeps() && num_dispatched.load(std::memory_order_acquire) != num_expected)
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

				if (num_workers >= num_oversubscribed)
					std::this_thread::yield();
			}
		}

		idle_wait.stop();

		for (std::thread& worker : workers)
			worker.join();

		while (tree.try_remove(producer_context) != nullptr)
			;

		CHECK(tree.get_stats().num_total_joblets == 0);

		producer_context.flush();
	}

	INFO(failed_num_workers << " workers, burst " << first_failed_burst);
	CHECK(!has_hung);
	CHECK(num_stranded == 0);
}

// Verifies that preferred_mask stays active across contention retries and falls back to other
// subtrees only when no preferred subtree is idle.
TEST_CASE("claim_idle_worker keeps the preferred mask across retries", "[joblet_tree][unit]")
{
	idle_tree_t tree(4);

	idle_context_t worker0(tree, 0);
	idle_context_t worker1(tree, 1);
	idle_context_t worker2(tree, 2);
	idle_context_t worker3(tree, 3);
	idle_context_t producer(tree, 0);

	idle_job_t jobs[3];

	const uint64_t near_mask = (1ULL << 2) | (1ULL << 3);

	// 1. Direct preference: subtrees 0, 2, and 3 are idle; near_mask selects 2 before 0.
	tree.announce_idle(worker0);
	tree.announce_idle(worker2);
	tree.announce_idle(worker3);

	const joblet_idle_mask_t mask1 = tree.add(producer, jobs[0], 0);
	CHECK(mask1 == ((1ULL << 0) | (1ULL << 2) | (1ULL << 3)));
	CHECK(tree.claim_idle_worker(mask1, near_mask) == 2);

	// 2. Retry stays inside preferred_mask: bit 2 in mask1 is stale after the claim above.
	// The retry reads {0, 3} and must select 3 instead of 0.
	CHECK(tree.claim_idle_worker(mask1, near_mask) == 3);

	// 3. Fallback when no preferred subtree is idle: bits 2 and 3 in mask1 are both claimed.
	// The retry reads {0} and falls back to 0.
	CHECK(tree.claim_idle_worker(mask1, near_mask) == 0);
	CHECK(tree.claim_idle_worker(mask1, near_mask) == idle_tree_t::k_no_idle_worker);

	// 4. Retry notices a newly idle preferred subtree: mask2 holds {0, 2}, another claim takes 2,
	// and worker 3 announces before this claim runs. The retry reads {0, 3} and selects 3 over 0.
	tree.announce_idle(worker0);
	tree.announce_idle(worker2);
	const joblet_idle_mask_t mask2 = tree.add(producer, jobs[1], 0);
	CHECK(mask2 == ((1ULL << 0) | (1ULL << 2)));

	CHECK(tree.claim_idle_worker(mask2, 1ULL << 2) == 2);
	tree.announce_idle(worker3);

	CHECK(tree.claim_idle_worker(mask2, near_mask) == 3);

	// 5. Empty preferred_mask falls back to the lowest idle bit (0); empty idle_mask claims none.
	tree.announce_idle(worker1);
	const joblet_idle_mask_t mask3 = tree.add(producer, jobs[2], 0);
	CHECK(mask3 == ((1ULL << 0) | (1ULL << 1)));
	CHECK(tree.claim_idle_worker(joblet_idle_mask_t(0), near_mask) == idle_tree_t::k_no_idle_worker);
	CHECK(tree.claim_idle_worker(mask3, 0) == 0);
	CHECK(tree.claim_idle_worker(mask3, 0) == 1);
	CHECK(tree.claim_idle_worker(mask3, 0) == idle_tree_t::k_no_idle_worker);

	while (tree.try_remove(worker0) != nullptr)
		;

	// 6. eligible_mask restricts claims to a worker class, including across contention retries.
	static_assert(!tree_t::k_add_ends_on_full_barrier);
	static_assert(idle_tree_t::k_add_ends_on_full_barrier);

	const uint64_t class_b_mask = (1ULL << 1) | (1ULL << 3);
	tree.announce_idle(worker0);
	tree.announce_idle(worker1);
	tree.announce_idle(worker2);
	tree.announce_idle(worker3);

	const joblet_idle_mask_t mask4 = tree.add(producer, jobs[0], 0);
	CHECK(mask4 == ((1ULL << 0) | (1ULL << 1) | (1ULL << 2) | (1ULL << 3)));

	// Prefer bit 3 inside class_b_mask; bits 0 and 2 must never be claimed.
	CHECK(tree.claim_idle_worker(mask4, 1ULL << 3, class_b_mask) == 3);
	CHECK(tree.claim_idle_worker(mask4, 1ULL << 3, class_b_mask) == 1);
	CHECK(tree.claim_idle_worker(mask4, 1ULL << 3, class_b_mask) == idle_tree_t::k_no_idle_worker);
	CHECK(tree.claim_idle_worker(mask4, idle_tree_t::k_all_subtrees_mask, 0) == idle_tree_t::k_no_idle_worker);

	// Subtrees 0 and 2 remain idle for a claim whose eligible_mask includes them.
	const uint64_t class_a_mask = (1ULL << 0) | (1ULL << 2);
	CHECK(tree.claim_idle_worker(mask4, class_a_mask, class_a_mask) == 0);
	CHECK(tree.claim_idle_worker(mask4, class_a_mask, class_a_mask) == 2);
	CHECK(tree.claim_idle_worker(mask4, class_a_mask, class_a_mask) == idle_tree_t::k_no_idle_worker);

	while (tree.try_remove(worker0) != nullptr)
		;

	CHECK(tree.get_stats().num_total_joblets == 0);

	worker0.flush();
	worker1.flush();
	worker2.flush();
	worker3.flush();
	producer.flush();
}

// Verifies that get_idle_mask reports idle subtrees after boost_n and reflects subsequent claims.
TEST_CASE("get_idle_mask returns waiting subtrees after boost_n", "[joblet_tree][unit]")
{
	idle_tree_t tree(2);

	idle_context_t worker0(tree, 0);
	idle_context_t worker1(tree, 1);
	idle_context_t producer(tree, 0);
	idle_tree_t::boost_context_t boost_context(tree);

	idle_job_t high_job;
	idle_job_t low_job;

	CHECK(tree.get_idle_mask() == 0);

	CHECK(tree.add(producer, high_job, uint32_t(joblet_priority_t::high)) == 0);
	CHECK(tree.add(producer, low_job, uint32_t(joblet_priority_t::low)) == 0);

	tree.announce_idle(worker0);
	tree.announce_idle(worker1);

	CHECK(tree.boost_n(boost_context, 1) == 1);

	const joblet_idle_mask_t mask = tree.get_idle_mask();
	CHECK(mask == ((1ULL << 0) | (1ULL << 1)));

	CHECK(tree.claim_idle_worker(mask) == 0);
	CHECK(tree.get_idle_mask() == (1ULL << 1));

	CHECK(tree.cancel_idle(worker1));
	CHECK(tree.get_idle_mask() == 0);

	CHECK(tree.try_remove(worker0) == &high_job);
	CHECK(tree.try_remove(worker0) == &low_job);
	CHECK(tree.get_stats().num_total_joblets == 0);

	worker0.flush();
	worker1.flush();
	producer.flush();
}

// A heartbeat thread calls boost_n alongside parked workers and wakes through get_idle_mask
// whenever boost_n raises work. Overflow bursts exercise boosts on both leaves and spill lists.
TEST_CASE("boost_n with get_idle_mask strands no work under workers parked on the idle mask", "[joblet_tree][unit]")
{
	static constexpr uint32_t k_num_subtrees = 4;
	static constexpr uint32_t k_num_retries_before_parking = 1;
	static constexpr uint32_t k_seed_burst = 32;
	static constexpr uint32_t k_num_bursts = 200;
	static constexpr uint32_t k_max_small_burst = 12;
	static constexpr uint32_t k_overflow_burst_period = 100;
	static constexpr uint32_t k_overflow_burst = (k_num_subtrees * k_num_joblets_per_subtree * 5) / 4;
	static constexpr std::chrono::seconds k_hang_timeout{ 30 };

	const uint32_t worker_counts[] = { 1, 2, 4, 8 };

	uint32_t num_stranded = 0;
	uint32_t failed_num_workers = 0;
	uint32_t first_failed_burst = 0;
	uint64_t total_boosted = 0;
	bool has_hung = false;

	for (uint32_t config_index = 0; config_index < 4 && num_stranded == 0 && !has_hung; ++config_index)
	{
		const uint32_t num_workers = worker_counts[config_index];

		std::mt19937 random(config_index + 100);
		std::uniform_int_distribution<uint32_t> small_burst(2, k_max_small_burst);

		std::vector<uint32_t> bursts(k_num_bursts);
		uint64_t num_joblets = k_seed_burst;

		for (uint32_t burst_index = 0; burst_index < k_num_bursts; ++burst_index)
		{
			bursts[burst_index] = (burst_index % k_overflow_burst_period) == k_overflow_burst_period - 1 ? k_overflow_burst : small_burst(random);
			num_joblets += bursts[burst_index];
		}

		std::vector<idle_job_t> pool(num_joblets);
		uint64_t next_joblet = 0;
		std::atomic<uint64_t> num_dispatched{ 0 };
		std::atomic<bool> stop_heartbeat{ false };

		// Odd while the heartbeat runs boost_n or its wake check, even while the heartbeat is idle.
		std::atomic<uint64_t> heartbeat_epoch{ 0 };
		std::atomic<uint64_t> heartbeat_boosted{ 0 };

		idle_tree_t tree(k_num_subtrees);
		idle_wait_t idle_wait(num_workers, k_num_subtrees);

		const auto dispatch = [&](idle_context_t&, joblet_t*)
		{
			num_dispatched.fetch_add(1, std::memory_order_release);
		};

		std::vector<std::thread> workers;
		workers.reserve(num_workers);

		for (uint32_t worker_index = 0; worker_index < num_workers; ++worker_index)
		{
			workers.emplace_back([&, worker_index]()
			{
				const uint32_t subtree_index = worker_index % k_num_subtrees;

				idle_context_t context(tree, subtree_index);
				run_idle_worker(tree, context, idle_wait, worker_index, subtree_index, k_num_retries_before_parking, dispatch);
			});
		}

		idle_context_t producer_context(tree);
		uint64_t num_expected = 0;

		// Park every worker and seed high and low work before the heartbeat starts. On a loaded
		// 2-core host, workers can otherwise drain every burst before the heartbeat calls boost_n.
		// Omit wake_after_add here so the heartbeat wakes a worker through get_idle_mask() after
		// boost_n raises the low-priority work.
		{
			const auto hang_deadline = std::chrono::steady_clock::now() + k_hang_timeout;
			uint32_t num_polls = 0;

			while (!idle_wait.every_worker_sleeps())
			{
				if ((++num_polls % 1024) == 0 && std::chrono::steady_clock::now() >= hang_deadline)
				{
					has_hung = true;
					break;
				}

				std::this_thread::yield();
			}

			if (!has_hung)
			{
				for (uint32_t index = 0; index < k_seed_burst; ++index)
				{
					const uint32_t priority = (index & 1) == 0 ? uint32_t(joblet_priority_t::high) : uint32_t(joblet_priority_t::low);
					(void)tree.add(producer_context, pool[next_joblet++], priority);
				}

				num_expected += k_seed_burst;
			}
		}

		std::thread heartbeat([&]()
		{
			idle_tree_t::boost_context_t boost_context(tree);
			uint64_t local_boosted = 0;

			while (!stop_heartbeat.load(std::memory_order_relaxed))
			{
				heartbeat_epoch.fetch_add(1, std::memory_order_release);

				const uint32_t num_boosted = tree.boost_n(boost_context, 16);

				if (num_boosted != 0)
				{
					local_boosted += num_boosted;
					idle_wait.wake_after_add(tree, tree.get_idle_mask());
					heartbeat_boosted.fetch_add(num_boosted, std::memory_order_release);
				}

				heartbeat_epoch.fetch_add(1, std::memory_order_release);
				std::this_thread::yield();
			}

			total_boosted += local_boosted;
		});

		if (!has_hung)
		{
			const auto hang_deadline = std::chrono::steady_clock::now() + k_hang_timeout;
			uint32_t num_polls = 0;

			while (num_dispatched.load(std::memory_order_acquire) != num_expected)
			{
				if (heartbeat_boosted.load(std::memory_order_acquire) != 0)
				{
					const uint64_t epoch_before = heartbeat_epoch.load(std::memory_order_acquire);

					if ((epoch_before & 1) == 0 && idle_wait.every_worker_sleeps())
					{
						const uint64_t epoch_after = heartbeat_epoch.load(std::memory_order_acquire);

						if (epoch_after == epoch_before && num_dispatched.load(std::memory_order_acquire) != num_expected)
						{
							num_stranded = uint32_t(num_expected - num_dispatched.load(std::memory_order_acquire));
							failed_num_workers = num_workers;
							first_failed_burst = 0;
							break;
						}
					}
				}

				if ((++num_polls % 1024) == 0 && std::chrono::steady_clock::now() >= hang_deadline)
				{
					has_hung = true;
					break;
				}

				std::this_thread::yield();
			}
		}

		for (uint32_t burst_index = 0; burst_index < k_num_bursts && num_stranded == 0 && !has_hung; ++burst_index)
		{
			const uint32_t burst_size = bursts[burst_index];

			for (uint32_t index = 0; index < burst_size; ++index)
			{
				idle_job_t& job = pool[next_joblet++];
				const uint32_t priority = (index & 1) == 0 ? uint32_t(joblet_priority_t::high) : uint32_t(joblet_priority_t::low);

				idle_wait.wake_after_add(tree, tree.add(producer_context, job, priority));
			}

			num_expected += burst_size;

			const auto hang_deadline = std::chrono::steady_clock::now() + k_hang_timeout;
			uint32_t num_polls = 0;

			while (num_dispatched.load(std::memory_order_acquire) != num_expected)
			{
				const uint64_t epoch_before = heartbeat_epoch.load(std::memory_order_acquire);

				if ((epoch_before & 1) == 0 && idle_wait.every_worker_sleeps())
				{
					const uint64_t epoch_after = heartbeat_epoch.load(std::memory_order_acquire);

					if (epoch_after == epoch_before && num_dispatched.load(std::memory_order_acquire) != num_expected)
					{
						num_stranded = uint32_t(num_expected - num_dispatched.load(std::memory_order_acquire));
						failed_num_workers = num_workers;
						first_failed_burst = burst_index;
						break;
					}
				}

				if ((++num_polls % 1024) == 0 && std::chrono::steady_clock::now() >= hang_deadline)
				{
					has_hung = true;
					break;
				}

				std::this_thread::yield();
			}
		}

		stop_heartbeat.store(true, std::memory_order_release);
		heartbeat.join();

		idle_wait.stop();

		for (std::thread& worker : workers)
			worker.join();

		while (tree.try_remove(producer_context) != nullptr)
			;

		CHECK(tree.get_stats().num_total_joblets == 0);

		producer_context.flush();
	}

	INFO(failed_num_workers << " workers, burst " << first_failed_burst);
	CHECK(!has_hung);
	CHECK(num_stranded == 0);
	CHECK(total_boosted > 0);
}

#if defined(JOBLET_HAS_ASSERT_CHECKS) && JOBLET_TEST_CAN_FORK
TEST_CASE("assert checks catch idle wake context generation mismatch", "[joblet_tree][unit]")
{
	tree_buffer_t buffer(idle_tree_t::calculate_size(1));
	idle_tree_t* tree = idle_tree_t::make(buffer.data(), buffer.size(), 1);
	REQUIRE(tree != nullptr);

	idle_context_t stale_context(*tree);
	REQUIRE(stale_context.is_valid());

	stale_context.flush();
	idle_tree_t::destroy(tree);

	tree = idle_tree_t::make(buffer.data(), buffer.size(), 1);
	REQUIRE(tree != nullptr);

	CHECK(terminates_with_trap([&]() { tree->announce_idle(stale_context); }));
	CHECK(terminates_with_trap([&]() { (void)tree->cancel_idle(stale_context); }));

	idle_tree_t::destroy(tree);
}
#endif
