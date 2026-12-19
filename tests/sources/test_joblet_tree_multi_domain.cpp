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

// This file instantiates multi-domain trees, so it requires the full tree implementation.
#define JOBLET_EXTERN_TEMPLATE_IMPL
#include "test_utils.h"

#include <joblet/joblet_tree.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <initializer_list>
#include <random>
#include <thread>
#include <type_traits>
#include <vector>

using namespace joblet;

// These tests verify k_topology set to multi_domain, which builds a four-level tree.
// Domains hold 1 to 64 subtrees each.
// The cases cover layouts, cross-domain scans, entry borrows, spills, masks, boost, tags, and idle wake.
// They also verify the no-miss guarantee and concurrent stress paths.
//
// Each settings struct derives from test_settings_t, so every build variant tests its own flags.

namespace
{
	struct multi_settings_t : joblet_test::test_settings_t
	{
		static constexpr joblet_tree_topology_t k_topology = joblet_tree_topology_t::multi_domain;
	};

	// Use small subtrees so full-tree tests need few joblets and 4096-subtree trees use little memory.
	struct small_multi_settings_t : joblet_test::test_settings_t
	{
		static constexpr joblet_tree_topology_t k_topology = joblet_tree_topology_t::multi_domain;
		static constexpr uint32_t k_num_leaf_nodes_per_subtree = 2;
		static constexpr uint32_t k_num_joblets_per_leaf_node = 4;
	};

	struct starved_multi_settings_t : joblet_test::test_settings_t
	{
		static constexpr joblet_tree_topology_t k_topology = joblet_tree_topology_t::multi_domain;
		static constexpr uint32_t k_starved_removal_period = 4;
	};

	struct tagged_multi_settings_t : joblet_test::test_settings_t
	{
		static constexpr joblet_tree_topology_t k_topology = joblet_tree_topology_t::multi_domain;
		static constexpr bool k_joblet_tags = true;
	};

	struct idle_multi_settings_t : joblet_test::test_settings_t
	{
		static constexpr joblet_tree_topology_t k_topology = joblet_tree_topology_t::multi_domain;
		static constexpr bool k_idle_wake = true;
	};

	using multi_tree_t = joblet_tree_t<4, multi_settings_t>;
	using multi_context_t = multi_tree_t::thread_context_t;

	using small_multi_tree_t = joblet_tree_t<4, small_multi_settings_t>;
	using small_multi_context_t = small_multi_tree_t::thread_context_t;

	// Stores the priority that the test assigns to the joblet on add.
	struct priority_job_t : joblet_t
	{
		uint32_t priority = 0;
	};

	template<class tree_type>
	static uint32_t num_accounted_entries(const typename tree_type::tree_stats_t& stats)
	{
		return stats.num_free_entries + stats.num_total_joblets - stats.num_spilled_joblets;
	}

	// Allocates an aligned buffer for placement construction with make().
	class multi_buffer_t
	{
	public:
		explicit multi_buffer_t(size_t size)
			: m_data(::operator new(size, std::align_val_t(multi_tree_t::k_buffer_alignment)))
			, m_size(size)
		{
		}

		~multi_buffer_t() { ::operator delete(m_data, std::align_val_t(multi_tree_t::k_buffer_alignment)); }

		multi_buffer_t(const multi_buffer_t&) = delete;
		multi_buffer_t& operator=(const multi_buffer_t&) = delete;

		void* data() const { return m_data; }
		size_t size() const { return m_size; }

	private:
		void* m_data;
		size_t m_size;
	};

	// Removes up to num_joblets entries, or stops after 16 misses in a row.
	// A miss can occur because try_remove is best effort when a stale bit or deferred clear exists.
	template<class tree_type, class context_type, class remove_t>
	static uint32_t remove_all(context_type& context, uint32_t num_joblets, remove_t&& remove)
	{
		uint32_t num_removed = 0;
		uint32_t num_misses = 0;

		while (num_removed < num_joblets && num_misses < 16)
		{
			if (remove(context) != nullptr)
			{
				++num_removed;
				num_misses = 0;
			}
			else
			{
				++num_misses;
			}
		}

		return num_removed;
	}
}

// The topology setting changes the tree type and raises the limit to 4096 subtrees.
static_assert(multi_tree_t::k_max_subtrees == 4096);
static_assert(multi_tree_t::k_max_domains == 64);
static_assert(multi_tree_t::k_max_subtrees_per_domain == 64);
static_assert(!std::is_same_v<multi_tree_t, joblet_test::tree_t>);
static_assert(!std::is_same_v<multi_context_t, joblet_test::thread_context_t>);
static_assert(sizeof(multi_tree_t) % multi_tree_t::k_buffer_alignment == 0);
static_assert(multi_tree_t::calculate_size(65) > multi_tree_t::calculate_size(64));
static_assert(multi_tree_t::calculate_size(0) < multi_tree_t::calculate_size(1));
static_assert(multi_tree_t::calculate_size(4097) == multi_tree_t::calculate_size(0));

namespace
{
	constexpr uint32_t k_layout_1_3_4[] = { 1, 3, 4 };
	constexpr uint32_t k_layout_48_48[] = { 48, 48 };
	constexpr uint32_t k_layout_32_64[] = { 32, 64 };
	constexpr uint32_t k_layout_2_2[] = { 2, 2 };
	constexpr uint32_t k_layout_2_3[] = { 2, 3 };

	// A custom domain layout uses at least as much memory as the uniform layout for the same subtree count.
	static_assert(multi_tree_t::calculate_size(k_layout_48_48, 2) == multi_tree_t::calculate_size(96));
	static_assert(multi_tree_t::calculate_size(k_layout_1_3_4, 3) >= multi_tree_t::calculate_size(8));
}

TEST_CASE("tree of domains lays out uniform domains of 64", "[joblet_tree][unit]")
{
	for (const uint32_t num_subtrees : { 1U, 64U, 65U, 96U, 128U, 256U })
	{
		multi_tree_t tree(num_subtrees);
		REQUIRE(tree.is_valid());

		const uint32_t num_domains = (num_subtrees + 63) / 64;
		CHECK(tree.get_num_domains() == num_domains);

		uint32_t num_counted_subtrees = 0;
		for (uint32_t domain_index = 0; domain_index < num_domains; ++domain_index)
		{
			const uint32_t domain_size = tree.get_domain_size(domain_index);
			CHECK(domain_size == (std::min)(64U, num_subtrees - domain_index * 64));

			for (uint32_t local_index = 0; local_index < domain_size; ++local_index)
			{
				const uint32_t subtree_index = tree.subtree_index_of(domain_index, local_index);
				CHECK(subtree_index == num_counted_subtrees + local_index);
				CHECK(tree.domain_index_of(subtree_index) == domain_index);
			}

			num_counted_subtrees += domain_size;
		}

		CHECK(num_counted_subtrees == num_subtrees);

		const auto stats = tree.get_stats();
		CHECK(stats.num_subtrees == num_subtrees);
		CHECK(stats.num_free_entries == num_subtrees * multi_tree_t::k_num_joblets_per_subtree);
	}

	// Out-of-range subtree counts produce an invalid tree with zero domains.
	{
		multi_tree_t tree(0);
		CHECK(!tree.is_valid());
		CHECK(tree.get_num_domains() == 0);

		multi_context_t context;
		CHECK(!context.initialize(tree));
	}

	{
		small_multi_tree_t tree(4097);
		CHECK(!tree.is_valid());
	}
}

TEST_CASE("tree of domains lays out the domains of the caller", "[joblet_tree][unit]")
{
	const auto check_layout = [](const uint32_t* domain_sizes, uint32_t num_domains)
	{
		multi_tree_t tree(domain_sizes, num_domains);
		REQUIRE(tree.is_valid());
		CHECK(tree.get_num_domains() == num_domains);

		uint32_t first_subtree_index = 0;
		for (uint32_t domain_index = 0; domain_index < num_domains; ++domain_index)
		{
			CHECK(tree.get_domain_size(domain_index) == domain_sizes[domain_index]);
			CHECK(tree.subtree_index_of(domain_index, 0) == first_subtree_index);

			for (uint32_t local_index = 0; local_index < domain_sizes[domain_index]; ++local_index)
				CHECK(tree.domain_index_of(first_subtree_index + local_index) == domain_index);

			first_subtree_index += domain_sizes[domain_index];
		}

		CHECK(tree.get_stats().num_subtrees == first_subtree_index);
		CHECK(tree.get_stats().num_free_entries == first_subtree_index * multi_tree_t::k_num_joblets_per_subtree);
	};

	check_layout(k_layout_1_3_4, 3);
	check_layout(k_layout_48_48, 2);
	check_layout(k_layout_32_64, 2);

	// Invalid domain layouts produce an invalid tree.
	{
		const uint32_t empty_domain[] = { 2, 0, 3 };
		multi_tree_t tree(empty_domain, 3);
		CHECK(!tree.is_valid());
	}

	{
		const uint32_t large_domain[] = { 65 };
		multi_tree_t tree(large_domain, 1);
		CHECK(!tree.is_valid());
	}

	{
		multi_tree_t tree(k_layout_2_2, 0);
		CHECK(!tree.is_valid());
	}

	{
		multi_tree_t tree(nullptr, 2);
		CHECK(!tree.is_valid());
	}

	{
		std::vector<uint32_t> too_many_domains(65, 1);
		small_multi_tree_t tree(too_many_domains.data(), uint32_t(too_many_domains.size()));
		CHECK(!tree.is_valid());
	}

	// Verify the maximum valid layout: 64 domains of 64 subtrees.
	{
		std::vector<uint32_t> full_domains(64, 64);
		small_multi_tree_t tree(full_domains.data(), uint32_t(full_domains.size()));
		REQUIRE(tree.is_valid());
		CHECK(tree.get_stats().num_subtrees == 4096);
		CHECK(tree.domain_index_of(4095) == 63);
	}
}

TEST_CASE("tree of domains builds in the buffer of the caller", "[joblet_tree][unit]")
{
	const size_t size = multi_tree_t::calculate_size(k_layout_1_3_4, 3);
	multi_buffer_t buffer(size);

	CHECK(multi_tree_t::make(buffer.data(), size - 1, k_layout_1_3_4, 3) == nullptr);

	multi_tree_t* tree = multi_tree_t::make(buffer.data(), size, k_layout_1_3_4, 3);
	REQUIRE(tree != nullptr);
	REQUIRE(tree->is_valid());
	CHECK(tree->get_num_domains() == 3);
	CHECK(tree->get_domain_size(2) == 4);

	{
		multi_context_t context(*tree, 7);
		priority_job_t joblet;
		tree->add(context, joblet, 2);
		CHECK(tree->try_remove(context) == &joblet);
	}

	multi_tree_t::destroy(tree);

	// Reuse the same buffer for a uniform layout.
	const size_t uniform_size = multi_tree_t::calculate_size(8);
	REQUIRE(uniform_size <= size);

	tree = multi_tree_t::make(buffer.data(), uniform_size, 8);
	REQUIRE(tree != nullptr);
	CHECK(tree->get_num_domains() == 1);
	CHECK(tree->get_domain_size(0) == 8);
	multi_tree_t::destroy(tree);
}

TEST_CASE("tree of domains reaches every subtree from every other one", "[joblet_tree][unit]")
{
	const auto check_reach = [](auto& tree)
	{
		using tree_type = std::remove_reference_t<decltype(tree)>;
		using context_type = typename tree_type::thread_context_t;

		const uint32_t num_subtrees = tree.get_stats().num_subtrees;

		// Step by a prime stride on large trees so the loop visits subtrees in every domain.
		const uint32_t step = num_subtrees > 64 ? 61 : 1;

		for (uint32_t adder_index = 0; adder_index < num_subtrees; adder_index += step)
		{
			const uint32_t taker_index = (adder_index * 7 + num_subtrees / 2 + 1) % num_subtrees;

			context_type adder(tree, adder_index);
			context_type taker(tree, taker_index);

			priority_job_t joblet;
			tree.add(adder, joblet, adder_index % 4);

			joblet_t* removed = nullptr;
			for (uint32_t attempt = 0; attempt < 4 && removed == nullptr; ++attempt)
				removed = tree.try_remove(taker);

			INFO("adder " << adder_index << " taker " << taker_index);
			CHECK(removed == &joblet);
			CHECK(tree.try_remove(taker) == nullptr);
			CHECK(tree.try_remove(adder) == nullptr);
		}
	};

	{
		multi_tree_t tree(k_layout_1_3_4, 3);
		check_reach(tree);
	}

	{
		multi_tree_t tree(k_layout_32_64, 2);
		check_reach(tree);
	}

	for (const uint32_t num_subtrees : { 65U, 96U, 128U, 256U, 4096U })
	{
		small_multi_tree_t tree(num_subtrees);
		REQUIRE(tree.is_valid());
		check_reach(tree);
	}
}

TEST_CASE("tree of domains removes in priority order across domains", "[joblet_tree][unit]")
{
	multi_tree_t tree(k_layout_1_3_4, 3);

	const uint32_t num_subtrees = tree.get_stats().num_subtrees;

	std::vector<multi_context_t> contexts(num_subtrees);
	for (uint32_t subtree_index = 0; subtree_index < num_subtrees; ++subtree_index)
		REQUIRE(contexts[subtree_index].initialize(tree, subtree_index));

	std::vector<priority_job_t> joblets(num_subtrees * 16);
	for (size_t joblet_index = 0; joblet_index < joblets.size(); ++joblet_index)
	{
		priority_job_t& joblet = joblets[joblet_index];
		joblet.priority = uint32_t((joblet_index * 5) % 4);
		tree.add(contexts[joblet_index % num_subtrees], joblet, joblet.priority);
	}

	// One context removes every joblet and checks that priorities never decrease.
	multi_context_t& taker = contexts[2];

	uint32_t last_priority = 0;
	bool is_in_order = true;
	const uint32_t num_removed = remove_all<multi_tree_t>(taker, uint32_t(joblets.size()), [&](multi_context_t& context)
		{
			joblet_t* joblet = tree.try_remove(context);

			if (joblet != nullptr)
			{
				const uint32_t priority = static_cast<priority_job_t*>(joblet)->priority;
				is_in_order &= priority >= last_priority;
				last_priority = priority;
			}

			return joblet;
		});

	CHECK(num_removed == joblets.size());
	CHECK(is_in_order);

	for (multi_context_t& context : contexts)
		context.flush();

	CHECK(tree.get_stats().num_free_entries == num_subtrees * multi_tree_t::k_num_joblets_per_subtree);
}

TEST_CASE("tree of domains borrows free entries from other domains before it spills", "[joblet_tree][unit]")
{
	small_multi_tree_t tree(k_layout_2_3, 2);

	static constexpr uint32_t k_num_subtrees = 5;
	static constexpr uint32_t k_capacity = k_num_subtrees * small_multi_tree_t::k_num_joblets_per_subtree;

	// One context in domain 1 fills the entire tree.
	// It borrows entries from its own domain and then from domain 0.
	small_multi_context_t adder(tree, 4);

	std::vector<priority_job_t> joblets(k_capacity * 2);
	for (uint32_t joblet_index = 0; joblet_index < k_capacity; ++joblet_index)
		tree.add(adder, joblets[joblet_index], 1);

	adder.flush();

	{
		const auto stats = tree.get_stats();
		CHECK(stats.num_total_joblets == k_capacity);
		CHECK(stats.num_spilled_joblets == 0);
		CHECK(stats.num_free_entries == 0);
	}

	// Additional joblets spill because no free entries remain.
	for (uint32_t joblet_index = k_capacity; joblet_index < joblets.size(); ++joblet_index)
		tree.add(adder, joblets[joblet_index], 1);

	{
		const auto stats = tree.get_stats();
		CHECK(stats.num_total_joblets == joblets.size());
		CHECK(stats.num_spilled_joblets == k_capacity);
	}

	// A context in domain 0 drains both resident and spilled joblets.
	small_multi_context_t taker(tree, 0);
	const uint32_t num_removed = remove_all<small_multi_tree_t>(taker, uint32_t(joblets.size()), [&](small_multi_context_t& context) { return tree.try_remove(context); });
	CHECK(num_removed == joblets.size());

	adder.flush();
	taker.flush();

	const auto stats = tree.get_stats();
	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_free_entries == k_capacity);

	// Refill to capacity to verify that every freed entry is reachable without a spill.
	for (uint32_t joblet_index = 0; joblet_index < k_capacity; ++joblet_index)
		tree.add(taker, joblets[joblet_index], 0);

	taker.flush();
	CHECK(tree.get_stats().num_spilled_joblets == 0);

	CHECK(remove_all<small_multi_tree_t>(adder, k_capacity, [&](small_multi_context_t& context) { return tree.try_remove(context); }) == k_capacity);

	adder.flush();
	taker.flush();
}

TEST_CASE("tree of domains evicts and spills when full and hands every joblet back", "[joblet_tree][unit]")
{
	small_multi_tree_t tree(k_layout_2_2, 2);

	static constexpr uint32_t k_num_subtrees = 4;
	static constexpr uint32_t k_capacity = k_num_subtrees * small_multi_tree_t::k_num_joblets_per_subtree;

	std::vector<small_multi_context_t> contexts(k_num_subtrees);
	for (uint32_t subtree_index = 0; subtree_index < k_num_subtrees; ++subtree_index)
		REQUIRE(contexts[subtree_index].initialize(tree, subtree_index));

	// Fill the tree with priority 3 work, then add higher-priority work to force evictions and spills.
	std::vector<priority_job_t> joblets(k_capacity * 4);
	for (size_t joblet_index = 0; joblet_index < joblets.size(); ++joblet_index)
	{
		priority_job_t& joblet = joblets[joblet_index];
		joblet.priority = joblet_index < k_capacity ? 3 : uint32_t(joblet_index % 3);
		tree.add(contexts[joblet_index % k_num_subtrees], joblet, joblet.priority);
	}

	{
		for (small_multi_context_t& context : contexts)
			context.flush();

		const auto stats = tree.get_stats();
		CHECK(stats.num_total_joblets == joblets.size());
		CHECK(stats.num_spilled_joblets != 0);
		CHECK(num_accounted_entries<small_multi_tree_t>(stats) == k_capacity);
	}

	std::vector<uint32_t> num_removed_by_priority(small_multi_tree_t::k_num_priorities, 0);
	uint32_t num_removed = 0;
	uint32_t num_misses = 0;

	while (num_removed < joblets.size() && num_misses < 64)
	{
		joblet_t* joblet = tree.try_remove(contexts[(num_removed + num_misses) % k_num_subtrees]);

		if (joblet == nullptr)
		{
			++num_misses;
			continue;
		}

		++num_removed_by_priority[static_cast<priority_job_t*>(joblet)->priority];
		++num_removed;
	}

	CHECK(num_removed == joblets.size());
	CHECK(num_removed_by_priority[3] == k_capacity);

	for (small_multi_context_t& context : contexts)
		context.flush();

	const auto stats = tree.get_stats();
	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_spilled_joblets == 0);
	CHECK(stats.num_free_entries == k_capacity);
}

TEST_CASE("tree of domains limits a masked removal to the domains of its steal mask", "[joblet_tree][unit]")
{
	// Domain 0 holds subtrees 0 and 1; domain 1 holds subtrees 2 and 3.
	multi_tree_t tree(k_layout_2_2, 2);

	multi_context_t taker(tree, 0);
	multi_context_t neighbour(tree, 1);
	multi_context_t remote(tree, 2);

	const auto take = [&](uint64_t steal_mask) -> priority_job_t*
	{
		// Retry up to 4 times because a masked drain returns nullptr when it clears a stale bit.
		for (uint32_t attempt = 0; attempt < 4; ++attempt)
		{
			if (joblet_t* joblet = tree.try_remove(taker, ~0U, steal_mask))
				return static_cast<priority_job_t*>(joblet);
		}

		return nullptr;
	};

	priority_job_t neighbour_joblet;
	priority_job_t remote_joblet;
	neighbour_joblet.priority = 1;
	remote_joblet.priority = 1;

	tree.add(neighbour, neighbour_joblet, 1);
	tree.add(remote, remote_joblet, 1);

	// A steal mask of 0 checks only the caller's subtree, which is empty.
	CHECK(take(0) == nullptr);

	// Domain 0 reaches the neighbour subtree but not the remote subtree.
	CHECK(take(1ULL << 0) == &neighbour_joblet);
	CHECK(take(1ULL << 0) == nullptr);

	// Domain 1 reaches the remote subtree.
	CHECK(take(1ULL << 1) == &remote_joblet);
	CHECK(take(multi_tree_t::k_all_domains_mask) == nullptr);

	// A steal mask must not invert priority order against unmasked work.
	// Because priority 2 sits in the local subtree, the call takes priority 1 from domain 1 first.
	priority_job_t own_joblet;
	own_joblet.priority = 2;
	tree.add(taker, own_joblet, 2);
	tree.add(remote, remote_joblet, 1);

	CHECK(take(0) == &remote_joblet);
	CHECK(take(0) == &own_joblet);

	// Clear the stale priority 2 bit left by deferred leaf clear before the next check.
	// Without lower-priority local work, the mask leaves domain 1 work untouched.
	CHECK(tree.try_remove(taker) == nullptr);
	tree.add(remote, remote_joblet, 1);
	CHECK(take(1ULL << 0) == nullptr);
	CHECK(take(multi_tree_t::k_all_domains_mask) == &remote_joblet);

	// The priority mask excludes priorities whose bit is 0.
	tree.add(neighbour, neighbour_joblet, 1);
	CHECK(tree.try_remove(taker, 1U << 2, multi_tree_t::k_all_domains_mask) == nullptr);
	CHECK(tree.try_remove(taker, 1U << 1, multi_tree_t::k_all_domains_mask) == &neighbour_joblet);

	taker.flush();
	neighbour.flush();
	remote.flush();
}

TEST_CASE("tree of domains takes spilled work in a masked removal", "[joblet_tree][unit]")
{
	small_multi_tree_t tree(k_layout_2_2, 2);

	static constexpr uint32_t k_capacity = 4 * small_multi_tree_t::k_num_joblets_per_subtree;

	small_multi_context_t adder(tree, 3);
	small_multi_context_t taker(tree, 0);

	std::vector<priority_job_t> joblets(k_capacity * 2);
	for (priority_job_t& joblet : joblets)
	{
		joblet.priority = 1;
		tree.add(adder, joblet, 1);
	}

	CHECK(tree.get_stats().num_spilled_joblets != 0);

	// The spill lists belong to the adder's subtree in domain 1.
	// A domain 0 mask drains domain 0 resident entries and any spilled joblets that refill them.
	// Resident entries in domain 1 remain in place.
	const uint32_t num_removed_in_domain = remove_all<small_multi_tree_t>(taker, uint32_t(joblets.size()),
		[&](small_multi_context_t& context) { return tree.try_remove(context, 1U << 1, 1ULL << 0); });

	CHECK(num_removed_in_domain >= 2 * small_multi_tree_t::k_num_joblets_per_subtree);
	CHECK(num_removed_in_domain <= joblets.size() - 2 * small_multi_tree_t::k_num_joblets_per_subtree);

	const uint32_t num_removed = remove_all<small_multi_tree_t>(taker, uint32_t(joblets.size()) - num_removed_in_domain,
		[&](small_multi_context_t& context) { return tree.try_remove(context, 1U << 1, 1ULL << 1); });

	CHECK(num_removed_in_domain + num_removed == joblets.size());

	adder.flush();
	taker.flush();
	CHECK(tree.get_stats().num_total_joblets == 0);
	CHECK(tree.get_stats().num_free_entries == k_capacity);
}

TEST_CASE("tree of domains answers contains_below across domains", "[joblet_tree][unit]")
{
	small_multi_tree_t tree(k_layout_2_3, 2);
	small_multi_context_t adder(tree, 4);
	small_multi_context_t taker(tree, 0);

	CHECK(!tree.contains_below(3));

	priority_job_t resident;
	tree.add(adder, resident, 1);

	CHECK(!tree.contains_below(0));
	CHECK(!tree.contains_below(1));
	CHECK(tree.contains_below(2));

	// A set bit may lie until a miss clears it, so drain to nullptr before the check.
	REQUIRE(tree.try_remove(taker) == &resident);
	CHECK(tree.try_remove(taker) == nullptr);
	CHECK(tree.try_remove(adder) == nullptr);
	CHECK(!tree.contains_below(3));

	adder.flush();
	taker.flush();
}

TEST_CASE("tree of domains raises resident and spilled joblets with boost_n", "[joblet_tree][unit]")
{
	small_multi_tree_t tree(k_layout_2_3, 2);

	static constexpr uint32_t k_capacity = 5 * small_multi_tree_t::k_num_joblets_per_subtree;

	std::vector<small_multi_context_t> contexts(5);
	for (uint32_t subtree_index = 0; subtree_index < 5; ++subtree_index)
		REQUIRE(contexts[subtree_index].initialize(tree, subtree_index));

	small_multi_tree_t::boost_context_t boost_context(tree);
	REQUIRE(boost_context.is_valid());

	// Keep one priority 0 joblet in the tree so boost_n treats priority 3 work as starved.
	priority_job_t urgent;
	tree.add(contexts[0], urgent, 0);

	// Add twice the capacity at priority 3 across all subtrees so half spills.
	std::vector<priority_job_t> joblets(k_capacity * 2);
	for (size_t joblet_index = 0; joblet_index < joblets.size(); ++joblet_index)
		tree.add(contexts[joblet_index % 5], joblets[joblet_index], 3);

	CHECK(tree.get_stats().num_spilled_joblets != 0);

	for (uint32_t call = 0; call < 256 && tree.get_stats().num_joblets[3] != 0; ++call)
		(void)tree.boost_n(boost_context, uint32_t(joblets.size()));

	{
		const auto stats = tree.get_stats();
		CHECK(stats.num_joblets[0] == 1);
		CHECK(stats.num_joblets[3] == 0);
		CHECK(stats.num_joblets[1] + stats.num_joblets[2] == joblets.size());
		CHECK(stats.num_total_joblets == joblets.size() + 1);
	}

	REQUIRE(tree.try_remove(contexts[4]) == &urgent);

	const uint32_t num_removed = remove_all<small_multi_tree_t>(contexts[2], uint32_t(joblets.size()),
		[&](small_multi_context_t& context) { return tree.try_remove(context); });

	CHECK(num_removed == joblets.size());

	for (small_multi_context_t& context : contexts)
		context.flush();

	CHECK(tree.get_stats().num_free_entries == k_capacity);
}

TEST_CASE("tree of domains walks spilled boost cursor across domains in subtree order", "[joblet_tree][unit]")
{
	// Domain 0 holds {0}, domain 1 holds {1, 2, 3}, and domain 2 holds {4, 5, 6, 7}.
	small_multi_tree_t tree(k_layout_1_3_4, 3);

	static constexpr uint32_t k_num_subtrees = 8;
	static constexpr uint32_t k_capacity = k_num_subtrees * small_multi_tree_t::k_num_joblets_per_subtree;

	std::vector<small_multi_context_t> contexts(k_num_subtrees);
	for (uint32_t subtree_index = 0; subtree_index < k_num_subtrees; ++subtree_index)
		REQUIRE(contexts[subtree_index].initialize(tree, subtree_index));

	small_multi_tree_t::boost_context_t boost_context(tree);
	REQUIRE(boost_context.is_valid());

	// Fill every resident slot with priority 0 so all priority 2 joblets spill onto their own subtrees.
	std::vector<priority_job_t> urgent_joblets(k_capacity);
	for (uint32_t joblet_index = 0; joblet_index < k_capacity; ++joblet_index)
	{
		urgent_joblets[joblet_index].priority = 0;
		tree.add(contexts[joblet_index % k_num_subtrees], urgent_joblets[joblet_index], 0);
	}

	// Spill two joblets on subtrees 1, 2, and 5 while domain 0 stays empty.
	const uint32_t spilled_owners[] = { 1, 1, 2, 2, 5, 5 };
	std::vector<priority_job_t> spilled_joblets(6);
	for (size_t joblet_index = 0; joblet_index < spilled_joblets.size(); ++joblet_index)
	{
		spilled_joblets[joblet_index].priority = spilled_owners[joblet_index];
		tree.add(contexts[spilled_owners[joblet_index]], spilled_joblets[joblet_index], 2);
	}

	REQUIRE(tree.get_stats().num_spilled_joblets == 6);

	// Four single-joblet boosts must visit subtrees 1, 2, and 5, then wrap back to 1.
	for (uint32_t call = 0; call < 4; ++call)
		CHECK(tree.boost_n(boost_context, 1) == 1);

	{
		const auto stats = tree.get_stats();
		CHECK(stats.num_joblets[1] == 4);
		CHECK(stats.num_joblets[2] == 2);
	}

	// Remove all priority 0 joblets so the six spilled joblets move into resident slots.
	const uint32_t num_urgent_removed = remove_all<small_multi_tree_t>(contexts[0], k_capacity,
		[&](small_multi_context_t& context) { return tree.try_remove(context, 1U << 0); });
	REQUIRE(num_urgent_removed == k_capacity);

	// Expect two boosted joblets from subtree 1, one from subtree 2, and one from subtree 5.
	uint32_t boosted_by_subtree[k_num_subtrees] = {};
	const uint32_t num_boosted_removed = remove_all<small_multi_tree_t>(contexts[0], 4,
		[&](small_multi_context_t& context)
		{
			joblet_t* joblet = tree.try_remove(context, 1U << 1);
			if (joblet != nullptr)
				++boosted_by_subtree[static_cast<priority_job_t*>(joblet)->priority];
			return joblet;
		});

	CHECK(num_boosted_removed == 4);
	CHECK(boosted_by_subtree[1] == 2);
	CHECK(boosted_by_subtree[2] == 1);
	CHECK(boosted_by_subtree[5] == 1);

	// Drain the two unboosted priority 2 joblets.
	const uint32_t num_remaining_removed = remove_all<small_multi_tree_t>(contexts[0], 2,
		[&](small_multi_context_t& context) { return tree.try_remove(context); });
	CHECK(num_remaining_removed == 2);

	for (small_multi_context_t& context : contexts)
		context.flush();

	CHECK(tree.get_stats().num_free_entries == k_capacity);
}

TEST_CASE("tree of domains serves a starved priority from another domain", "[joblet_tree][unit]")
{
	using starved_tree_t = joblet_tree_t<4, starved_multi_settings_t>;

	starved_tree_t tree(k_layout_2_2, 2);
	starved_tree_t::thread_context_t taker(tree, 0);
	starved_tree_t::thread_context_t urgent_adder(tree, 1);
	starved_tree_t::thread_context_t starved_adder(tree, 3);

	// Place priority 1 in domain 0 and priority 3 in domain 1.
	// With k_starved_removal_period set to 4, every fourth removal serves priority 3.
	std::vector<priority_job_t> joblets(400);
	for (size_t joblet_index = 0; joblet_index < joblets.size(); ++joblet_index)
	{
		const bool is_urgent = joblet_index < 200;
		joblets[joblet_index].priority = is_urgent ? 1 : 3;
		tree.add(is_urgent ? urgent_adder : starved_adder, joblets[joblet_index], joblets[joblet_index].priority);
	}

	uint32_t num_starved_before_drain = 0;
	uint32_t num_removed = 0;
	for (uint32_t step = 0; step < 100; ++step)
	{
		joblet_t* joblet = tree.try_remove(taker);
		if (joblet == nullptr)
			continue;

		++num_removed;
		if (static_cast<priority_job_t*>(joblet)->priority == 3)
			++num_starved_before_drain;
	}

	CHECK(num_starved_before_drain >= 20);

	// A masked starved removal respects the steal mask, so domain 1 priority 3 work stays untouched.
	uint32_t num_starved_in_mask = 0;
	for (uint32_t step = 0; step < 40; ++step)
	{
		joblet_t* joblet = tree.try_remove(taker, ~0U, 1ULL << 0);
		if (joblet == nullptr)
			continue;

		++num_removed;
		if (static_cast<priority_job_t*>(joblet)->priority == 3)
			++num_starved_in_mask;
	}

	CHECK(num_starved_in_mask == 0);

	num_removed += remove_all<starved_tree_t>(taker, uint32_t(joblets.size()) - num_removed,
		[&](starved_tree_t::thread_context_t& context) { return tree.try_remove(context); });

	CHECK(num_removed == joblets.size());

	taker.flush();
	urgent_adder.flush();
	starved_adder.flush();
}

TEST_CASE("tree of domains keeps the tags", "[joblet_tree][unit]")
{
	using tagged_tree_t = joblet_tree_t<4, tagged_multi_settings_t>;

	tagged_tree_t tree(k_layout_1_3_4, 3);
	tagged_tree_t::thread_context_t adder(tree, 6);
	tagged_tree_t::thread_context_t taker(tree, 0);

	std::vector<joblet_t> joblets(300);
	for (size_t joblet_index = 0; joblet_index < joblets.size(); ++joblet_index)
		tree.add(adder, make_joblet_ptr(joblets[joblet_index], uint32_t(joblet_index % 8)), uint32_t(joblet_index % 4));

	uint32_t num_removed = 0;
	uint32_t num_misses = 0;
	bool are_tags_kept = true;

	while (num_removed < joblets.size() && num_misses < 16)
	{
		joblet_ptr_t joblet = tree.try_remove(taker);
		if (joblet == nullptr)
		{
			++num_misses;
			continue;
		}

		const size_t joblet_index = size_t(get_joblet(joblet) - joblets.data());
		are_tags_kept &= get_joblet_tag(joblet) == uint32_t(joblet_index % 8);
		++num_removed;
	}

	CHECK(num_removed == joblets.size());
	CHECK(are_tags_kept);

	adder.flush();
	taker.flush();
}

TEST_CASE("tree of domains returns the idle bit of a domain to an add", "[joblet_tree][unit]")
{
	using idle_tree_t = joblet_tree_t<4, idle_multi_settings_t>;

	// Domain 0 holds subtrees 0 and 1; domain 1 holds subtrees 2, 3, and 4.
	idle_tree_t tree(k_layout_2_3, 2);
	idle_tree_t::thread_context_t producer(tree, 0);
	idle_tree_t::thread_context_t near_worker(tree, 1);
	idle_tree_t::thread_context_t far_worker(tree, 3);

	joblet_t joblet;

	// No worker is idle, so add returns an empty idle mask.
	CHECK(tree.add(producer, joblet, 0) == joblet_idle_mask_t(0));
	REQUIRE(tree.try_remove(producer) == &joblet);

	// After far_worker announces idle and misses, add returns domain 1's bit.
	tree.announce_idle(far_worker);
	CHECK(tree.try_remove(far_worker) == nullptr);

	joblet_idle_mask_t idle_mask = tree.add(producer, joblet, 1);
	CHECK(uint64_t(idle_mask) == (1ULL << 1));
	CHECK(tree.claim_idle_worker(idle_mask) == 3);

	// The first claim clears the worker bit, so a second claim finds no idle worker.
	CHECK(tree.claim_idle_worker(idle_mask) == idle_tree_t::k_no_idle_worker);
	CHECK(tree.try_remove(far_worker) == &joblet);

	// When two domains hold idle workers, the preferred domain mask selects domain 1 first.
	tree.announce_idle(near_worker);
	tree.announce_idle(far_worker);

	idle_mask = tree.add(producer, joblet, 1);
	CHECK(uint64_t(idle_mask) == 3);
	CHECK(tree.claim_idle_worker(idle_mask, 1ULL << 1) == 3);
	CHECK(tree.claim_idle_worker(idle_mask, 1ULL << 1) == 1);
	CHECK(tree.claim_idle_worker(idle_mask) == idle_tree_t::k_no_idle_worker);
	REQUIRE(tree.try_remove(near_worker) == &joblet);

	// eligible_mask restricts claims to eligible domains and leaves other domains idle.
	tree.announce_idle(near_worker);
	tree.announce_idle(far_worker);

	idle_mask = tree.add(producer, joblet, 1);
	CHECK(uint64_t(idle_mask) == 3);
	CHECK(tree.claim_idle_worker(idle_mask, 1ULL << 0, 1ULL << 1) == 3);
	CHECK(tree.claim_idle_worker(idle_mask, 1ULL << 0, 1ULL << 1) == idle_tree_t::k_no_idle_worker);
	CHECK(tree.claim_idle_worker(idle_mask, 1ULL << 0, 1ULL << 0) == 1);
	CHECK(tree.claim_idle_worker(idle_mask) == idle_tree_t::k_no_idle_worker);
	REQUIRE(tree.try_remove(near_worker) == &joblet);

	// cancel_idle leaves the top domain bit set; a claim that finds an empty domain clears it.
	tree.announce_idle(far_worker);
	CHECK(tree.cancel_idle(far_worker));
	CHECK(!tree.cancel_idle(far_worker));

	idle_mask = tree.get_idle_mask();
	CHECK(tree.claim_idle_worker(idle_mask) == idle_tree_t::k_no_idle_worker);
	CHECK(uint64_t(tree.get_idle_mask()) == 0);

	producer.flush();
	near_worker.flush();
	far_worker.flush();
}

// Deterministic no-miss test for multi_domain, matching test_joblet_tree_park.cpp.
// With no concurrent call, try_remove must return a joblet whenever the tree is non-empty.
// Deferred clears leave stale bits in the local domain, so the walk must scan every set top bit.
TEST_CASE("tree of domains misses no work when no other call runs", "[joblet_tree][unit]")
{
	static constexpr uint32_t k_num_contexts = 7;
	static constexpr uint32_t k_num_steps = 200000;

	small_multi_tree_t tree(k_layout_2_3, 2);

	const uint32_t capacity = tree.get_stats().num_free_entries;

	std::vector<small_multi_context_t> contexts(k_num_contexts);
	for (uint32_t context_index = 0; context_index < k_num_contexts; ++context_index)
		REQUIRE(contexts[context_index].initialize(tree, context_index % 5));

	std::vector<joblet_t> joblets(capacity + capacity / 4);
	std::vector<joblet_t*> free_joblets;
	free_joblets.reserve(joblets.size());

	for (joblet_t& joblet : joblets)
		free_joblets.push_back(&joblet);

	std::mt19937 random(5);
	uint32_t num_in_tree = 0;
	uint32_t num_missed = 0;
	uint32_t first_missed_step = 0;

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
			target = wave == 0 ? uint32_t(joblets.size()) : (wave < 4 ? 1 + random() % 4 : 1 + random() % capacity);
		}

		small_multi_context_t& context = contexts[random() % k_num_contexts];
		const bool do_add = is_filling ? (random() % 4) != 0 : (random() % 4) == 0;

		if (do_add && !free_joblets.empty())
		{
			joblet_t* joblet = free_joblets.back();
			free_joblets.pop_back();

			tree.add(context, *joblet, random() % small_multi_tree_t::k_num_priorities);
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

	for (small_multi_context_t& context : contexts)
	{
		while (tree.try_remove(context) != nullptr)
			--num_in_tree;
	}

	CHECK(num_in_tree == 0);

	for (small_multi_context_t& context : contexts)
		context.flush();

	CHECK(tree.get_stats().num_free_entries == capacity);
}

// Runs concurrent adds and removals past capacity across multiple domains to race cascades and clears.
// Every joblet must return once, no thread may stall while work remains, and all free entries must recover.
//
// Thread N binds to subtree (N * subtree_stride) % num_subtrees.
// Odd threads use a single-domain steal mask so masked walks race concurrently.
static void check_concurrent_adds_and_removals_strand_nothing(small_multi_tree_t& tree, uint32_t num_threads, uint32_t subtree_stride,
	uint32_t num_joblets_per_thread, uint32_t num_steal_domains, std::initializer_list<uint32_t> refill_subtree_indices)
{
	const uint32_t num_subtrees = tree.get_stats().num_subtrees;
	const uint32_t capacity = tree.get_stats().num_free_entries;
	const uint32_t num_joblets = num_threads * num_joblets_per_thread;

	std::vector<small_multi_context_t> contexts(num_threads);
	for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
		REQUIRE(contexts[thread_index].initialize(tree, (thread_index * subtree_stride) % num_subtrees));

	std::vector<joblet_t> joblets(num_joblets > capacity ? num_joblets : capacity);
	std::vector<std::atomic<uint32_t>> num_seen(num_joblets);
	std::atomic<uint32_t> num_removed{0};
	std::atomic<uint32_t> num_ready{0};
	std::atomic<bool> is_stuck{false};

	std::vector<std::thread> threads;
	for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
	{
		threads.emplace_back([&, thread_index]()
		{
			small_multi_context_t& context = contexts[thread_index];

			num_ready.fetch_add(1);
			while (num_ready.load() != num_threads)
				std::this_thread::yield();

			const auto take = [&](joblet_t* joblet)
			{
				num_seen[size_t(joblet - joblets.data())].fetch_add(1, std::memory_order_relaxed);
				num_removed.fetch_add(1, std::memory_order_relaxed);
			};

			const uint64_t steal_mask = (thread_index & 1) != 0 ? (1ULL << (thread_index % num_steal_domains)) : small_multi_tree_t::k_all_domains_mask;

			const auto remove = [&]() -> joblet_t*
			{
				if ((thread_index & 1) != 0)
					return tree.try_remove(context, ~0U, steal_mask);

				return tree.try_remove(context);
			};

			for (uint32_t joblet_index = 0; joblet_index < num_joblets_per_thread; ++joblet_index)
			{
				tree.add(context, joblets[thread_index * num_joblets_per_thread + joblet_index], joblet_index % small_multi_tree_t::k_num_priorities);

				if ((joblet_index % 3) == 0)
				{
					if (joblet_t* joblet = remove())
						take(joblet);
				}
			}

			// Drain with default try_remove so every thread can reach every domain.
			// Use a 2-second timeout instead of a miss count because 72 oversubscribed threads yield slowly.
			uint32_t num_misses_in_a_row = 0;
			std::chrono::steady_clock::time_point first_miss_time;
			while (num_removed.load(std::memory_order_relaxed) != num_joblets && !is_stuck.load(std::memory_order_relaxed))
			{
				if (joblet_t* joblet = tree.try_remove(context))
				{
					take(joblet);
					num_misses_in_a_row = 0;
					continue;
				}

				if (num_misses_in_a_row++ == 0)
					first_miss_time = std::chrono::steady_clock::now();
				else if ((num_misses_in_a_row % 1024) == 0 && std::chrono::steady_clock::now() - first_miss_time > std::chrono::seconds(2))
					is_stuck.store(true);

				std::this_thread::yield();
			}

			context.flush();
		});
	}

	for (std::thread& thread : threads)
		thread.join();

	// Abort the test on the first stalled round instead of waiting for every remaining round to time out.
	REQUIRE(!is_stuck.load());

	bool is_each_seen_once = true;
	for (const std::atomic<uint32_t>& count : num_seen)
		is_each_seen_once &= count.load() == 1;

	CHECK(is_each_seen_once);
	CHECK(num_removed.load() == num_joblets);

	{
		const auto stats = tree.get_stats();
		CHECK(stats.num_total_joblets == 0);
		CHECK(stats.num_free_entries == capacity);
	}

	// Stats still count entries in a subtree whose free bit was lost.
	// Refill to capacity from one context to force cross-domain borrows; any spill proves a lost free bit.
	// Refill from two different domains because a context skips the top bit for its own domain.
	for (const uint32_t refill_subtree_index : refill_subtree_indices)
	{
		small_multi_context_t refiller(tree, refill_subtree_index);

		for (uint32_t joblet_index = 0; joblet_index < capacity; ++joblet_index)
			tree.add(refiller, joblets[joblet_index], 0);

		refiller.flush();

		INFO("refill from subtree " << refill_subtree_index);
		CHECK(tree.get_stats().num_spilled_joblets == 0);
		CHECK(tree.get_stats().num_total_joblets == capacity);

		CHECK(remove_all<small_multi_tree_t>(refiller, capacity, [&](small_multi_context_t& context) { return tree.try_remove(context); }) == capacity);

		refiller.flush();
	}

	for (small_multi_context_t& context : contexts)
		context.flush();
}

TEST_CASE("tree of domains strands no work and no free entry under concurrent adds and removals", "[joblet_tree][unit]")
{
	static constexpr uint32_t k_num_threads = 8;

	// Use a fresh tree each round so a stranded bit fails that round directly.
	static constexpr uint32_t k_num_rounds = 200;

	for (uint32_t round = 0; round < k_num_rounds; ++round)
	{
		INFO("round " << round);

		// Alternate single-subtree domains so every subtree publish and clear also crosses the top level.
		const uint32_t mixed_domain_sizes[] = { 3, 1, 5 };
		const uint32_t single_domain_sizes[] = { 1, 1, 1, 1, 1, 1, 1, 1 };
		const bool is_mixed = (round & 1) == 0;

		small_multi_tree_t tree(is_mixed ? mixed_domain_sizes : single_domain_sizes, is_mixed ? 3 : 8);

		check_concurrent_adds_and_removals_strand_nothing(tree, k_num_threads, 2, tree.get_stats().num_free_entries * 8, 3, { 3U, 0U });
	}
}

// Stress test with 72 threads and 72 subtrees, above the 64-subtree limit of single_domain.
// Layouts test a full 64-subtree domain, five balanced domains, and 64 domains that fill the top mask.
//
// Stride 2 puts two threads on each even subtree and leaves odd subtrees unowned.
// Unowned subtrees expose lost domain or top bits because no local drain path can rescue them.
// Shared even subtrees force adds and clears to race on the same subtree.
TEST_CASE("tree of domains strands no work and no free entry with more than 64 threads", "[joblet_tree][unit]")
{
	static constexpr uint32_t k_num_threads = 72;

	// Use a fresh tree each round so a stranded bit fails that round directly.
	static constexpr uint32_t k_num_rounds = 30;

	std::vector<uint32_t> top_layout(63, 1);
	top_layout.push_back(9);

	const std::vector<uint32_t> layouts[] = {
		{ 64, 8 },
		{ 16, 16, 16, 16, 8 },
		top_layout,
	};

	for (uint32_t round = 0; round < k_num_rounds; ++round)
	{
		const std::vector<uint32_t>& domain_sizes = layouts[round % 3];

		INFO("round " << round << ", " << domain_sizes.size() << " domains");

		small_multi_tree_t tree(domain_sizes.data(), uint32_t(domain_sizes.size()));
		REQUIRE(tree.is_valid());
		REQUIRE(tree.get_stats().num_subtrees == k_num_threads);

		// Exceed capacity by 8x per thread to force evictions and spills, then refill from subtrees 71 and 0.
		const uint32_t num_joblets_per_thread = 8 * small_multi_tree_t::k_num_joblets_per_subtree;

		check_concurrent_adds_and_removals_strand_nothing(tree, k_num_threads, 2, num_joblets_per_thread, uint32_t(domain_sizes.size()), { 71U, 0U });
	}
}
