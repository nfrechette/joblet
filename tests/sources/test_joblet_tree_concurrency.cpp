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

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>
#include <vector>

using namespace joblet;
using namespace joblet_test;

TEST_CASE("tree add/add multi threaded", "[joblet_tree][unit]")
{
	// Repeat this case to increase schedule variation across threads.
	int iteration = GENERATE(range(0, 100)); (void)iteration;

	tree_t tree(2);

	thread_context_t main_context(tree);

	tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_subtrees == 2);
	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::realtime] == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::high] == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::normal] == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::low] == 0);

	std::vector<joblet_t> joblets(k_num_test_joblets * 2);

	// Pass the context as a parameter because each thread must use its own context.
	auto worker_body = [&](thread_context_t& context, uint32_t joblet_offset)
	{
		for (uint32_t i = 0; i < k_num_test_joblets; ++i)
		{
			tree.add(context, joblets[joblet_offset + i], (i % k_num_priorities));
		}
	};

	{
		std::thread worker0([&]()
		{
			thread_context_t worker_context(tree);

			worker_body(worker_context, 0);
		});

		worker_body(main_context, k_num_test_joblets);

		worker0.join();
	}

	stats = tree.get_stats();

	CHECK(stats.num_subtrees == 2);
	CHECK(stats.num_total_joblets == k_num_test_joblets * 2);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::realtime] == k_num_test_joblets_per_priority * 2);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::high] == k_num_test_joblets_per_priority * 2);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::normal] == k_num_test_joblets_per_priority * 2);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::low] == k_num_test_joblets_per_priority * 2);

	std::vector<bool> joblet_removed(k_num_test_joblets * 2);
	uint32_t num_removed = 0;
	while (joblet_t* joblet = tree.try_remove(main_context))
	{
		auto It = std::find_if(joblets.begin(), joblets.end(), [&](joblet_t& j) { return &j == joblet; });
		CHECK(It != joblets.end());

		std::ptrdiff_t index = std::distance(joblets.begin(), It);
		CHECK(joblet_removed[index] == false);

		joblet_removed[index] = true;
		++num_removed;
	}

	CHECK(num_removed == k_num_test_joblets * 2);

	stats = tree.get_stats();

	CHECK(stats.num_subtrees == 2);
	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::realtime] == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::high] == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::normal] == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::low] == 0);

	// Flush cached free entries so the tree destructor finds every entry free.
	// See joblet_thread_context_t::flush.
	main_context.flush();
}

TEST_CASE("tree add/add+remove multi threaded", "[joblet_tree][unit]")
{
	// Repeat this case to increase schedule variation across threads.
	int iteration = GENERATE(range(0, 100)); (void)iteration;

	tree_t tree(2);

	thread_context_t main_context(tree);

	tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_subtrees == 2);
	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::realtime] == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::high] == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::normal] == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::low] == 0);

	std::vector<joblet_t> joblets(k_num_test_joblets * 2);

	// Pass the context as a parameter because each thread must use its own context.
	auto worker_body_add = [&](thread_context_t& context, uint32_t joblet_offset)
	{
		for (uint32_t i = 0; i < k_num_test_joblets; ++i)
		{
			tree.add(context, joblets[joblet_offset + i], (i % k_num_priorities));
		}
	};

	{
		std::thread worker0([&]()
		{
			thread_context_t worker_context(tree);

			worker_body_add(worker_context, 0);
		});

		worker_body_add(main_context, k_num_test_joblets);

		worker0.join();
	}

	stats = tree.get_stats();

	CHECK(stats.num_subtrees == 2);
	CHECK(stats.num_total_joblets == k_num_test_joblets * 2);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::realtime] == k_num_test_joblets_per_priority * 2);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::high] == k_num_test_joblets_per_priority * 2);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::normal] == k_num_test_joblets_per_priority * 2);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::low] == k_num_test_joblets_per_priority * 2);

	// Drain from the main thread to verify both local removal and cross-subtree steals.
	{
		std::vector<bool> joblet_removed(k_num_test_joblets * 2);
		uint32_t num_removed = 0;

		while (joblet_t* joblet = tree.try_remove(main_context))
		{
			auto It = std::find_if(joblets.begin(), joblets.end(), [&](joblet_t& j) { return &j == joblet; });
			CHECK(It != joblets.end());

			std::ptrdiff_t index = std::distance(joblets.begin(), It);
			CHECK(joblet_removed[index] == false);

			joblet_removed[index] = true;
			++num_removed;
		}

		CHECK(num_removed == k_num_test_joblets * 2);
	}

	stats = tree.get_stats();

	CHECK(stats.num_subtrees == 2);
	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::realtime] == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::high] == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::normal] == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::low] == 0);

	// Flush cached free entries so the tree destructor finds every entry free.
	// See joblet_thread_context_t::flush.
	main_context.flush();
}

TEST_CASE("tree add/add+remove/remove multi threaded", "[joblet_tree][unit]")
{
	// Repeat this case to increase schedule variation across threads.
	int iteration = GENERATE(range(0, 100)); (void)iteration;

	tree_t tree(2);

	thread_context_t main_context(tree);

	tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_subtrees == 2);
	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::realtime] == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::high] == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::normal] == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::low] == 0);

	std::vector<joblet_t> joblets(k_num_test_joblets * 2);

	// Pass the context as a parameter because each thread must use its own context.
	auto worker_body_add = [&](thread_context_t& context, uint32_t joblet_offset)
	{
		for (uint32_t i = 0; i < k_num_test_joblets; ++i)
		{
			tree.add(context, joblets[joblet_offset + i], (i % k_num_priorities));
		}
	};

	{
		std::thread worker0([&]()
		{
			thread_context_t worker_context(tree);

			worker_body_add(worker_context, 0);
		});

		worker_body_add(main_context, k_num_test_joblets);

		worker0.join();
	}

	stats = tree.get_stats();

	CHECK(stats.num_subtrees == 2);
	CHECK(stats.num_total_joblets == k_num_test_joblets * 2);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::realtime] == k_num_test_joblets_per_priority * 2);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::high] == k_num_test_joblets_per_priority * 2);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::normal] == k_num_test_joblets_per_priority * 2);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::low] == k_num_test_joblets_per_priority * 2);

	{
		std::vector<std::atomic<bool>> joblet_removed(k_num_test_joblets * 2);
		std::atomic<uint32_t> num_removed(0);
		std::atomic<uint32_t> num_unknown(0);
		std::atomic<uint32_t> num_removed_twice(0);

		// try_remove is best effort, so a nullptr return does not prove that the tree is empty.
		// A concurrent call can miss work that another thread races on, and each attempt scans one
		// subtree per priority. Retry until consecutive misses reach this budget, and reset the
		// count on each success. A lost joblet still terminates the test so the tally reports it.
		static constexpr uint32_t k_num_empty_removals_before_giving_up = 1024;

		auto worker_body_remove = [&](thread_context_t& context)
		{
			uint32_t num_empty_removals = 0;

			while (num_empty_removals < k_num_empty_removals_before_giving_up)
			{
				joblet_t* joblet = tree.try_remove(context);
				if (joblet == nullptr)
				{
					++num_empty_removals;
					continue;
				}

				num_empty_removals = 0;

				// Catch2 macros are not thread safe. Record mismatches atomically and check them after join.
				const std::ptrdiff_t index = joblet - joblets.data();
				if (index < 0 || index >= (std::ptrdiff_t)joblets.size())
					num_unknown.fetch_add(1, std::memory_order_relaxed);
				else if (joblet_removed[index].exchange(true, std::memory_order_acq_rel))
					num_removed_twice.fetch_add(1, std::memory_order_relaxed);

				num_removed.fetch_add(1, std::memory_order_relaxed);
			}
		};

		{
			std::thread worker0([&]()
			{
				thread_context_t worker_context(tree);

				worker_body_remove(worker_context);
			});

			worker_body_remove(main_context);

			worker0.join();
		}

		CHECK(num_unknown.load(std::memory_order_relaxed) == 0);
		CHECK(num_removed_twice.load(std::memory_order_relaxed) == 0);
		CHECK(num_removed.load(std::memory_order_relaxed) == k_num_test_joblets * 2);
	}

	stats = tree.get_stats();

	CHECK(stats.num_subtrees == 2);
	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::realtime] == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::high] == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::normal] == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::low] == 0);

	// Flush cached free entries so the tree destructor finds every entry free.
	// See joblet_thread_context_t::flush.
	main_context.flush();
}

TEST_CASE("tree add/remove multi threaded", "[joblet_tree][unit]")
{
	// Repeat this case to increase schedule variation across threads.
	int iteration = GENERATE(range(0, 100)); (void)iteration;

	tree_t tree(2);

	thread_context_t main_context(tree);

	tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_subtrees == 2);
	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::realtime] == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::high] == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::normal] == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::low] == 0);

	std::vector<joblet_t> joblets(k_num_test_joblets);

	auto worker_body_add = [&]()
	{
		thread_context_t context(tree);

		for (uint32_t i = 0; i < k_num_test_joblets; ++i)
		{
			tree.add(context, joblets[i], (i % k_num_priorities));
		}
	};

	// Add on the worker thread while the main thread removes concurrently.
	{
		std::vector<std::atomic<bool>> joblet_removed(k_num_test_joblets);
		std::atomic<uint32_t> num_removed(0);

		auto worker_body_remove = [&]()
		{
			// Bound the loop with a wall-clock deadline so a tree bug cannot hang the test suite.
			// An iteration limit can expire before the OS schedules the producer thread.
			const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);

			uint32_t iter_count = 0;

			while (num_removed < k_num_test_joblets)
			{
				if (joblet_t* joblet = tree.try_remove(main_context))
				{
					auto It = std::find_if(joblets.begin(), joblets.end(), [&](joblet_t& j) { return &j == joblet; });
					CHECK(It != joblets.end());

					std::ptrdiff_t index = std::distance(joblets.begin(), It);
					bool was_removed = joblet_removed[index].exchange(true, std::memory_order_acq_rel);
					CHECK(was_removed == false);

					++num_removed;
				}

				// Check the clock periodically because each clock read costs as much as an empty removal.
				if ((++iter_count % 1024) == 0 && std::chrono::steady_clock::now() >= deadline)
					break;
			}
		};

		std::thread worker0(worker_body_add);

		worker_body_remove();

		worker0.join();

		CHECK(num_removed == k_num_test_joblets);
	}

	stats = tree.get_stats();

	CHECK(stats.num_subtrees == 2);
	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::realtime] == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::high] == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::normal] == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::low] == 0);

	// Flush cached free entries so the tree destructor finds every entry free.
	// See joblet_thread_context_t::flush.
	main_context.flush();
}

TEST_CASE("tree saturates every logical core", "[joblet_tree][unit]")
{
	// Repeat this case to increase schedule variation across threads.
	int iteration = GENERATE(range(0, 10)); (void)iteration;

	// Match the subtree count to the logical core count to exercise full machine width.
	// Clamp to k_max_subtrees because the root work mask is one word, and default to 4 if
	// hardware_concurrency returns 0.
	uint32_t num_threads = std::thread::hardware_concurrency();
	if (num_threads == 0)
		num_threads = 4;

	num_threads = std::min<uint32_t>(num_threads, k_max_subtrees);

	tree_t tree(num_threads);

	thread_context_t main_context(tree);

	tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_subtrees == num_threads);

	// Pre-register one context per worker in order. A context binds to its subtree at
	// initialization, not per thread. Contiguous registration assigns each worker a distinct
	// subtree, so each worker can fill its own subtree to capacity without overflow.
	std::vector<thread_context_t> contexts(num_threads);
	for (thread_context_t& context : contexts)
		context.initialize(tree);

	std::vector<joblet_t> joblets(size_t(num_threads) * k_num_joblets_per_subtree);
	std::vector<std::atomic<bool>> joblet_removed(joblets.size());
	std::atomic<uint32_t> num_removed(0);
	std::atomic<uint32_t> num_removed_twice(0);
	std::atomic<uint32_t> num_unknown(0);

	// Catch2 macros are not thread safe. Record mismatches atomically and check them after join.
	auto consume_joblet = [&](joblet_t* joblet)
	{
		const std::ptrdiff_t index = joblet - joblets.data();
		if (index < 0 || index >= (std::ptrdiff_t)joblets.size())
			num_unknown.fetch_add(1, std::memory_order_relaxed);
		else if (joblet_removed[index].exchange(true, std::memory_order_acq_rel))
			num_removed_twice.fetch_add(1, std::memory_order_relaxed);

		num_removed.fetch_add(1, std::memory_order_relaxed);
	};

	// Each worker fills its own subtree to capacity in parallel. Distinct subtrees isolate
	// leaf cache lines, so this phase stresses contention on the shared root work mask.
	auto worker_body_add = [&](thread_context_t& context, uint32_t thread_index)
	{
		const uint32_t joblet_offset = thread_index * k_num_joblets_per_subtree;

		for (uint32_t i = 0; i < k_num_joblets_per_subtree; ++i)
			tree.add(context, joblets[joblet_offset + i], (i % k_num_priorities));
	};

	{
		std::vector<std::thread> workers;
		workers.reserve(num_threads);

		for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
			workers.emplace_back(worker_body_add, std::ref(contexts[thread_index]), thread_index);

		for (std::thread& worker : workers)
			worker.join();
	}

	stats = tree.get_stats();

	CHECK(stats.num_total_joblets == num_threads * k_num_joblets_per_subtree);

	// All workers drain concurrently. Once a worker empties its own subtree, it steals from
	// other subtrees and contends on the root scan. Retry on nullptr with a budget that resets
	// on each success so a transient miss does not stop a worker early.
	static constexpr uint32_t k_num_empty_removals_before_giving_up = 1024;

	// Reuse the contexts from the add phase so each worker drains its own subtree first.
	auto worker_body_remove = [&](thread_context_t& context)
	{
		uint32_t num_empty_removals = 0;

		while (num_empty_removals < k_num_empty_removals_before_giving_up)
		{
			joblet_t* joblet = tree.try_remove(context);
			if (joblet == nullptr)
			{
				++num_empty_removals;
				continue;
			}

			num_empty_removals = 0;
			consume_joblet(joblet);
		}
	};

	{
		std::vector<std::thread> workers;
		workers.reserve(num_threads);

		for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
			workers.emplace_back(worker_body_remove, std::ref(contexts[thread_index]));

		for (std::thread& worker : workers)
			worker.join();
	}

	// Sweep on the main thread to collect any work that workers missed, rather than hang.
	while (joblet_t* joblet = tree.try_remove(main_context))
		consume_joblet(joblet);

	CHECK(num_unknown.load(std::memory_order_relaxed) == 0);
	CHECK(num_removed_twice.load(std::memory_order_relaxed) == 0);
	CHECK(num_removed.load(std::memory_order_relaxed) == num_threads * k_num_joblets_per_subtree);

	stats = tree.get_stats();

	CHECK(stats.num_total_joblets == 0);

	// Flush all contexts because this function owns the worker contexts after join.
	// See joblet_thread_context_t::flush.
	main_context.flush();

	for (thread_context_t& context : contexts)
		context.flush();
}

TEST_CASE("tree oversubscribes every logical core", "[joblet_tree][unit]")
{
	// Repeat this case to increase schedule variation across threads.
	int iteration = GENERATE(range(0, 10)); (void)iteration;

	// Run 1.5x as many threads as logical cores so the OS scheduler preempts threads mid-operation.
	// This exercises stalls between slot reservation and release and inside CAS loops.
	// For targeted single-subtree slot races, see the allocation integrity test, which places
	// four threads on one subtree.
	uint32_t num_subtrees = std::thread::hardware_concurrency();
	if (num_subtrees == 0)
		num_subtrees = 4;

	num_subtrees = std::min<uint32_t>(num_subtrees, k_max_subtrees);

	// Round up so a single-core machine still runs at least two threads.
	const uint32_t num_threads = num_subtrees + ((num_subtrees + 1) / 2);

	tree_t tree(num_subtrees);

	thread_context_t main_context(tree);

	tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_subtrees == num_subtrees);
	CHECK(num_threads > num_subtrees);

	// Consecutive registrations wrap modulo num_subtrees, so low subtrees host two threads that
	// share free masks and leaves. Each thread adds half a subtree of joblets so a shared
	// subtree cannot overflow even if every removal misses.
	static constexpr uint32_t k_num_adds_per_thread = k_num_joblets_per_subtree / 2;

	std::vector<joblet_t> joblets(size_t(num_threads) * k_num_adds_per_thread);
	std::vector<std::atomic<bool>> joblet_removed(joblets.size());
	std::atomic<uint32_t> num_removed(0);
	std::atomic<uint32_t> num_removed_twice(0);
	std::atomic<uint32_t> num_unknown(0);

	// Catch2 macros are not thread safe. Record mismatches atomically and check them after join.
	auto consume_joblet = [&](joblet_t* joblet)
	{
		const std::ptrdiff_t index = joblet - joblets.data();
		if (index < 0 || index >= (std::ptrdiff_t)joblets.size())
			num_unknown.fetch_add(1, std::memory_order_relaxed);
		else if (joblet_removed[index].exchange(true, std::memory_order_acq_rel))
			num_removed_twice.fetch_add(1, std::memory_order_relaxed);

		num_removed.fetch_add(1, std::memory_order_relaxed);
	};

	auto worker_body = [&](uint32_t thread_index)
	{
		thread_context_t context(tree);

		const uint32_t joblet_offset = thread_index * k_num_adds_per_thread;

		for (uint32_t i = 0; i < k_num_adds_per_thread; ++i)
		{
			tree.add(context, joblets[joblet_offset + i], (i % k_num_priorities));

			// A concurrent try_remove may return nullptr; the final sweep collects any leftover joblets.
			if (joblet_t* joblet = tree.try_remove(context))
				consume_joblet(joblet);
		}
	};

	{
		std::vector<std::thread> workers;
		workers.reserve(num_threads);

		for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
			workers.emplace_back(worker_body, thread_index);

		for (std::thread& worker : workers)
			worker.join();
	}

	// All workers have joined, so this single-thread sweep is exhaustive.
	while (joblet_t* joblet = tree.try_remove(main_context))
		consume_joblet(joblet);

	CHECK(num_unknown.load(std::memory_order_relaxed) == 0);
	CHECK(num_removed_twice.load(std::memory_order_relaxed) == 0);
	CHECK(num_removed.load(std::memory_order_relaxed) == num_threads * k_num_adds_per_thread);

	stats = tree.get_stats();

	CHECK(stats.num_total_joblets == 0);

	// Refill every subtree to capacity to verify that free masks did not leak or double-allocate
	// slots under preemption. The removal tally above only counts returned joblets and cannot
	// detect lost slots.
	//
	// Flush main_context first so its cached free entries return to its subtree before the refill.
	// See joblet_thread_context_t::flush.
	main_context.flush();

	std::vector<joblet_t> refill(size_t(num_subtrees) * k_num_joblets_per_subtree);

	{
		std::vector<std::thread> workers;
		workers.reserve(num_subtrees);

		for (uint32_t subtree_index = 0; subtree_index < num_subtrees; ++subtree_index)
		{
			const uint32_t joblet_offset = subtree_index * k_num_joblets_per_subtree;

			// One worker per subtree. Any contiguous run of N registrations modulo N visits
			// every subtree once, regardless of prior registrations, so no two workers share a
			// subtree during refill.
			workers.emplace_back([&tree, &refill, joblet_offset]()
			{
				thread_context_t context(tree);

				for (uint32_t i = 0; i < k_num_joblets_per_subtree; ++i)
					tree.add(context, refill[joblet_offset + i], (uint32_t)joblet_priority_t::normal);
			});
		}

		for (std::thread& worker : workers)
			worker.join();
	}

	stats = tree.get_stats();

	CHECK(stats.num_total_joblets == num_subtrees * k_num_joblets_per_subtree);

	while (tree.try_remove(main_context) != nullptr)
		;

	stats = tree.get_stats();

	CHECK(stats.num_total_joblets == 0);

	main_context.flush();
}

// Regression test for stranded work, which violates "a cleared bit may not lie".
//
// This test guards against a store-buffer race in clear_work_masks. If the restore path checks
// the root bit with a plain load, it races with a concurrent clearer. Each thread writes one
// mask and reads the other stale. That leaves a set subtree bit under a cleared root bit and
// hides work from the root scan.
//
// Once all workers join, a single-thread sweep from one context is exhaustive. No call races
// with it, and the descent falls back to the root scan. Any joblet that remains in the tree
// after this sweep is unreachable from the root.
//
// The churn and iteration counts come from measurements against the broken commit (12 of 12
// catches here, 9 of 12 at half churn). Re-measure against a broken build before you reduce
// these counts.
TEST_CASE("tree strands no work under oversubscription", "[joblet_tree][unit]")
{
	// Reproduction requires both oversubscription and multiple priorities. More threads than
	// subtrees causes preemption inside a shared subtree, and multiple priorities let a leaf
	// drain at one priority while another priority still holds work.
	static constexpr uint32_t k_num_subtrees = 4;
	static constexpr uint32_t k_num_adds_per_thread = 8192;
	static constexpr uint32_t k_num_iterations = 50;

	uint32_t num_threads = std::thread::hardware_concurrency() * 2;
	if (num_threads == 0)
		num_threads = 8;

	uint32_t num_stranded = 0;
	uint32_t first_failed_iteration = 0;

	for (uint32_t iteration = 0; iteration < k_num_iterations && num_stranded == 0; ++iteration)
	{
		tree_t tree(k_num_subtrees);

		thread_context_t main_context(tree);

		std::vector<joblet_t> joblets(size_t(num_threads) * k_num_adds_per_thread);

		{
			std::vector<std::thread> workers;
			workers.reserve(num_threads);

			for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
			{
				workers.emplace_back([&tree, &joblets, thread_index]()
				{
					thread_context_t context(tree);

					const uint32_t joblet_offset = thread_index * k_num_adds_per_thread;

					for (uint32_t i = 0; i < k_num_adds_per_thread; ++i)
					{
						tree.add(context, joblets[joblet_offset + i], (i % k_num_priorities));

						// Ignore nullptr returns so the tree population builds up above one joblet per thread.
						tree.try_remove(context);
					}
				});
			}

			for (std::thread& worker : workers)
				worker.join();
		}

		// No worker runs here, so this sweep is exhaustive and any leftover joblet is unreachable.
		while (tree.try_remove(main_context) != nullptr)
			;

		num_stranded = tree.get_stats().num_total_joblets;
		first_failed_iteration = iteration;

		// Drain each subtree directly so the tree is empty before destruction even if the check fails.
		// A local context reads its own subtree masks without the root mask.
		for (uint32_t index = 0; index < k_num_subtrees && tree.get_stats().num_total_joblets != 0; ++index)
		{
			thread_context_t local_context(tree);

			while (tree.try_remove(local_context) != nullptr)
				;
		}

		CHECK(tree.get_stats().num_total_joblets == 0);

		// The sweep above left this context holding the entries it released, so hand them back before
		// the tree checks that every one of them came home. See joblet_thread_context_t::flush.
		main_context.flush();
	}

	INFO("iteration " << first_failed_iteration);
	CHECK(num_stranded == 0);
}
