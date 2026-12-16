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

#include <joblet/joblet_dispatch.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <thread>
#include <vector>

using namespace joblet;

namespace
{
	struct dispatch_job_t : joblet_t
	{
		uint32_t priority = 0;
		uint32_t count = 0;
	};

	constexpr joblet_dispatch_topology_t k_dispatch_topologies[] = {
		joblet_dispatch_topology_t::single_domain,
		joblet_dispatch_topology_t::multi_domain,
	};

	// Each thread adds work to its own subtree and then removes until all jobs finish, which forces
	// fast threads to steal from slower ones.
	void run_multithreaded_add_and_remove(joblet_dispatch_tree_t& tree, uint32_t num_threads)
	{
		constexpr uint32_t k_jobs_per_thread = 1000;
		const uint32_t total_jobs = num_threads * k_jobs_per_thread;

		std::vector<dispatch_job_t> jobs(total_jobs);
		std::atomic<uint32_t> completed_count{0};
		std::atomic<uint32_t> invalid_context_count{0};
		std::vector<std::thread> threads;
		threads.reserve(num_threads);

		for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
		{
			threads.emplace_back([&, thread_index]()
			{
				joblet_dispatch_thread_context_t context(tree, thread_index);
				if (!context.is_valid())
				{
					invalid_context_count.fetch_add(1, std::memory_order_relaxed);
					return;
				}

				const uint32_t base = thread_index * k_jobs_per_thread;
				for (uint32_t i = 0; i < k_jobs_per_thread; ++i)
				{
					const uint32_t priority = i % k_dispatch_num_priorities;
					jobs[base + i].priority = priority;
					tree.add(context, jobs[base + i], priority);
				}

				while (completed_count.load(std::memory_order_acquire) < total_jobs)
				{
					if (joblet_t* joblet = tree.try_remove(context))
					{
						dispatch_job_t* job = static_cast<dispatch_job_t*>(joblet);
						++job->count;
						completed_count.fetch_add(1, std::memory_order_release);
					}
				}

				context.flush();
			});
		}

		for (std::thread& thread : threads)
			thread.join();

		REQUIRE(invalid_context_count.load() == 0);
		REQUIRE(completed_count.load() == total_jobs);
		for (const dispatch_job_t& job : jobs)
			REQUIRE(job.count == 1);

		REQUIRE(tree.get_stats().num_total_joblets == 0);
	}
}

TEST_CASE("dispatch load-time selection matches detected CPU features", "[joblet_dispatch][unit]")
{
	const joblet_cpu_features_t cpu = detect_cpu_features();

	for (const joblet_dispatch_topology_t topology : k_dispatch_topologies)
	{
		const joblet_dispatch_table_t& portable = get_portable_dispatch_table(topology);
		const joblet_dispatch_table_t& fast = get_fast_dispatch_table(topology);
		const joblet_dispatch_table_t& selected = get_dispatch_table(topology);

		REQUIRE(std::strcmp(portable.name, "portable") == 0);
		REQUIRE(std::strcmp(fast.name, "fast") == 0);
		REQUIRE(portable.topology == topology);
		REQUIRE(fast.topology == topology);

		// Only multi-domain tables accept domain layouts and support more than 64 subtrees.
		const bool has_domains = topology == joblet_dispatch_topology_t::multi_domain;
		REQUIRE((portable.make_tree_for_domains != nullptr) == has_domains);
		REQUIRE((fast.calculate_tree_size_for_domains != nullptr) == has_domains);
		REQUIRE(portable.max_subtrees == (has_domains ? 4096U : 64U));
		REQUIRE(fast.max_subtrees == portable.max_subtrees);

		// Both topologies of a build require the same CPU features.
		REQUIRE(fast.required_features.arm_lse == get_fast_dispatch_table().required_features.arm_lse);
		REQUIRE(fast.required_features.arm_rcpc == get_fast_dispatch_table().required_features.arm_rcpc);
		REQUIRE(fast.required_features.x86_64_v3 == get_fast_dispatch_table().required_features.x86_64_v3);

		// The portable table must always run on the current CPU.
		REQUIRE(can_run_dispatch_table(portable, cpu));

		// Load-time selection must match explicit CPU feature selection across both topologies.
		REQUIRE(&selected == &select_dispatch_table(cpu, topology));
		REQUIRE(can_run_dispatch_table(selected, cpu));
		REQUIRE(std::strcmp(selected.name, get_dispatch_table().name) == 0);

		// A CPU with no optional ISA features must fall back to the portable table when fast requires any.
		const joblet_cpu_features_t empty_cpu{};
		if (fast.required_features.arm_lse || fast.required_features.arm_rcpc || fast.required_features.x86_64_v3)
		{
			REQUIRE_FALSE(can_run_dispatch_table(fast, empty_cpu));
			REQUIRE(&select_dispatch_table(empty_cpu, topology) == &portable);
		}

		// A CPU with all optional ISA features must select the fast table.
		const joblet_cpu_features_t full_cpu{ true, true, true };
		REQUIRE(can_run_dispatch_table(fast, full_cpu));
		REQUIRE(&select_dispatch_table(full_cpu, topology) == &fast);
	}
}

TEST_CASE("dispatch default-constructed objects behave safely", "[joblet_dispatch][unit]")
{
	joblet_dispatch_tree_t empty_tree;
	REQUIRE_FALSE(empty_tree.is_valid());
	REQUIRE(empty_tree.get_table() == nullptr);
	REQUIRE_FALSE(empty_tree.contains_below(3));
	REQUIRE(empty_tree.get_stats().num_total_joblets == 0);

	joblet_dispatch_thread_context_t empty_thread_context;
	REQUIRE_FALSE(empty_thread_context.is_valid());
	empty_thread_context.flush();
	REQUIRE_FALSE(empty_thread_context.initialize(empty_tree));
	REQUIRE_FALSE(empty_thread_context.is_valid());

	joblet_dispatch_boost_context_t empty_boost_context;
	REQUIRE_FALSE(empty_boost_context.is_valid());
	REQUIRE_FALSE(empty_boost_context.initialize(empty_tree));
	REQUIRE_FALSE(empty_boost_context.is_valid());
	REQUIRE(empty_tree.boost_n(empty_boost_context, 4) == 0);

	// A tree with zero subtrees is invalid and refuses context bindings.
	joblet_dispatch_tree_t zero_tree(0);
	REQUIRE_FALSE(zero_tree.is_valid());
	REQUIRE(zero_tree.get_table() == &get_dispatch_table());
	REQUIRE_FALSE(empty_thread_context.initialize(zero_tree));
	REQUIRE_FALSE(empty_thread_context.is_valid());
	REQUIRE_FALSE(empty_boost_context.initialize(zero_tree));
	REQUIRE_FALSE(empty_boost_context.is_valid());

	// A single-domain table does not support domain layouts and refuses them.
	const uint32_t domain_sizes[] = { 2, 2 };
	joblet_dispatch_tree_t refused_tree(get_portable_dispatch_table(), domain_sizes, 2);
	REQUIRE_FALSE(refused_tree.is_valid());
	REQUIRE(refused_tree.get_table() == &get_portable_dispatch_table());

	// An invalid domain layout produces an invalid multi-domain tree.
	const uint32_t empty_domain_sizes[] = { 2, 0 };
	joblet_dispatch_tree_t invalid_tree(empty_domain_sizes, 2);
	REQUIRE_FALSE(invalid_tree.is_valid());
	REQUIRE(invalid_tree.get_table() == &get_dispatch_table(joblet_dispatch_topology_t::multi_domain));
	REQUIRE_FALSE(empty_thread_context.initialize(invalid_tree));

	joblet_dispatch_tree_t too_many_domains_tree(domain_sizes, 65);
	REQUIRE_FALSE(too_many_domains_tree.is_valid());
}

TEST_CASE("dispatch tree supports add, batch add, masked remove, contains_below, and boost", "[joblet_dispatch][unit]")
{
	const joblet_cpu_features_t cpu = detect_cpu_features();
	const joblet_dispatch_table_t* const tables[] = {
		&get_portable_dispatch_table(),
		&get_fast_dispatch_table(),
		&get_portable_dispatch_table(joblet_dispatch_topology_t::multi_domain),
		&get_fast_dispatch_table(joblet_dispatch_topology_t::multi_domain),
	};

	for (const joblet_dispatch_table_t* table : tables)
	{
		if (!can_run_dispatch_table(*table, cpu))
			continue;

		// Single add and priority order.
		{
			joblet_dispatch_tree_t tree(*table, 1);
			REQUIRE(tree.is_valid());
			REQUIRE(tree.get_table() == table);

			joblet_dispatch_thread_context_t context(tree, 0);
			REQUIRE(context.is_valid());

			constexpr uint32_t k_num_jobs = 128;
			std::vector<dispatch_job_t> jobs(k_num_jobs);

			for (uint32_t i = 0; i < k_num_jobs; ++i)
			{
				jobs[i].priority = i % k_dispatch_num_priorities;
				tree.add(context, jobs[i], jobs[i].priority);
			}

			REQUIRE(tree.contains_below(static_cast<uint32_t>(joblet_priority_t::low)));
			REQUIRE_FALSE(tree.contains_below(static_cast<uint32_t>(joblet_priority_t::realtime)));

			uint32_t last_priority = 0;
			uint32_t num_removed = 0;
			while (joblet_t* joblet = tree.try_remove(context))
			{
				dispatch_job_t* job = static_cast<dispatch_job_t*>(joblet);
				REQUIRE(job->priority >= last_priority);
				last_priority = job->priority;
				++job->count;
				++num_removed;
			}

			REQUIRE(num_removed == k_num_jobs);
			for (const dispatch_job_t& job : jobs)
				REQUIRE(job.count == 1);

			context.flush();
			REQUIRE(tree.get_stats().num_total_joblets == 0);
		}

		// Batch add and priority-masked removal.
		{
			joblet_dispatch_tree_t tree(*table, 1);
			REQUIRE(tree.is_valid());

			joblet_dispatch_thread_context_t context(tree);
			REQUIRE(context.is_valid());

			constexpr uint32_t k_batch_size = 32;
			std::vector<dispatch_job_t> high_jobs(k_batch_size);
			std::vector<dispatch_job_t> low_jobs(k_batch_size);
			std::vector<joblet_t*> high_ptrs(k_batch_size);
			std::vector<joblet_t*> low_ptrs(k_batch_size);

			for (uint32_t i = 0; i < k_batch_size; ++i)
			{
				high_jobs[i].priority = static_cast<uint32_t>(joblet_priority_t::high);
				low_jobs[i].priority = static_cast<uint32_t>(joblet_priority_t::low);
				high_ptrs[i] = &high_jobs[i];
				low_ptrs[i] = &low_jobs[i];
			}

			tree.add(context, high_ptrs.data(), k_batch_size, static_cast<uint32_t>(joblet_priority_t::high));
			tree.add(context, low_ptrs.data(), k_batch_size, static_cast<uint32_t>(joblet_priority_t::low));

			// Remove only low-priority work while high-priority work stays in the tree.
			const uint32_t low_mask = 1U << static_cast<uint32_t>(joblet_priority_t::low);
			uint32_t low_removed = 0;
			while (joblet_t* joblet = tree.try_remove(context, low_mask))
			{
				dispatch_job_t* job = static_cast<dispatch_job_t*>(joblet);
				REQUIRE(job->priority == static_cast<uint32_t>(joblet_priority_t::low));
				++low_removed;
			}
			REQUIRE(low_removed == k_batch_size);

			// Drain the high-priority work.
			uint32_t high_removed = 0;
			while (joblet_t* joblet = tree.try_remove(context))
			{
				dispatch_job_t* job = static_cast<dispatch_job_t*>(joblet);
				REQUIRE(job->priority == static_cast<uint32_t>(joblet_priority_t::high));
				++high_removed;
			}
			REQUIRE(high_removed == k_batch_size);

			context.flush();
			REQUIRE(tree.get_stats().num_total_joblets == 0);
		}

		// Priority boost through boost_context and boost_n.
		{
			joblet_dispatch_tree_t tree(*table, 1);
			REQUIRE(tree.is_valid());

			joblet_dispatch_thread_context_t context(tree, 0);
			joblet_dispatch_boost_context_t boost_context(tree);
			REQUIRE(context.is_valid());
			REQUIRE(boost_context.is_valid());

			dispatch_job_t high_job;
			high_job.priority = static_cast<uint32_t>(joblet_priority_t::high);
			dispatch_job_t low_job;
			low_job.priority = static_cast<uint32_t>(joblet_priority_t::low);

			tree.add(context, high_job, high_job.priority);
			tree.add(context, low_job, low_job.priority);

			// Boost raises the single low-priority joblet to normal priority.
			const uint32_t num_boosted = tree.boost_n(boost_context, 4);
			REQUIRE(num_boosted == 1);

			// A normal-priority mask must now return the boosted joblet.
			const uint32_t normal_mask = 1U << static_cast<uint32_t>(joblet_priority_t::normal);
			joblet_t* boosted_joblet = tree.try_remove(context, normal_mask);
			REQUIRE(boosted_joblet == &low_job);

			joblet_t* remaining_joblet = tree.try_remove(context);
			REQUIRE(remaining_joblet == &high_job);

			context.flush();
			REQUIRE(tree.get_stats().num_total_joblets == 0);
		}
	}
}

TEST_CASE("dispatch tree of domains holds its layout and steals across domains", "[joblet_dispatch][unit]")
{
	const joblet_cpu_features_t cpu = detect_cpu_features();
	const joblet_dispatch_table_t* const tables[] = {
		&get_portable_dispatch_table(joblet_dispatch_topology_t::multi_domain),
		&get_fast_dispatch_table(joblet_dispatch_topology_t::multi_domain),
	};

	// Domain 0 owns subtrees 0 and 1; domain 1 owns subtrees 2 through 4.
	const uint32_t domain_sizes[] = { 2, 3 };

	for (const joblet_dispatch_table_t* table : tables)
	{
		if (!can_run_dispatch_table(*table, cpu))
			continue;

		joblet_dispatch_tree_t tree(*table, domain_sizes, 2);
		REQUIRE(tree.is_valid());
		REQUIRE(tree.get_table() == table);

		joblet_dispatch_thread_context_t owner(tree, 4);
		joblet_dispatch_thread_context_t thief(tree, 0);
		REQUIRE(owner.is_valid());
		REQUIRE(thief.is_valid());

		constexpr uint32_t k_num_jobs = 64;
		std::vector<dispatch_job_t> jobs(k_num_jobs);

		for (uint32_t i = 0; i < k_num_jobs; ++i)
		{
			jobs[i].priority = i % k_dispatch_num_priorities;
			tree.add(owner, jobs[i], jobs[i].priority);
		}

		// A steal mask assigns one bit per domain, so a thief restricted to domain 0 cannot see domain 1.
		REQUIRE(tree.try_remove(thief, k_dispatch_all_priorities_mask, 1ULL << 0) == nullptr);

		// With domain 1 enabled in the steal mask, the thief drains domain 1 in priority order.
		uint32_t last_priority = 0;
		uint32_t num_removed = 0;
		while (joblet_t* joblet = tree.try_remove(thief, k_dispatch_all_priorities_mask, 1ULL << 1))
		{
			dispatch_job_t* job = static_cast<dispatch_job_t*>(joblet);
			REQUIRE(job->priority >= last_priority);
			last_priority = job->priority;
			++job->count;
			++num_removed;
		}

		REQUIRE(num_removed == k_num_jobs);
		for (const dispatch_job_t& job : jobs)
			REQUIRE(job.count == 1);

		owner.flush();
		thief.flush();
		REQUIRE(tree.get_stats().num_total_joblets == 0);
	}
}

TEST_CASE("dispatch tree handles multithreaded add and remove", "[joblet_dispatch][unit]")
{
	constexpr uint32_t k_num_threads = 4;

	joblet_dispatch_tree_t tree(k_num_threads);
	REQUIRE(tree.is_valid());

	run_multithreaded_add_and_remove(tree, k_num_threads);
}

TEST_CASE("dispatch tree of domains handles multithreaded add and remove", "[joblet_dispatch][unit]")
{
	// Two domains of two subtrees with one thread per subtree force steals across the top level.
	const uint32_t domain_sizes[] = { 2, 2 };

	joblet_dispatch_tree_t tree(domain_sizes, 2);
	REQUIRE(tree.is_valid());
	REQUIRE(tree.get_table()->topology == joblet_dispatch_topology_t::multi_domain);

	run_multithreaded_add_and_remove(tree, 4);
}
