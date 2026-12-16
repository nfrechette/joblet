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

#include <joblet/joblet_tree.h>

#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <vector>

using namespace joblet;

// Verifies that tree settings are part of the type and that distinct settings coexist in one TU.
// Also tests the joblet_impl::tree_settings concept against valid and invalid settings structs.
//
// This file omits test_utils.h on purpose so joblet_tree_t<4> always tests the default settings.

// Each struct violates one requirement of joblet_impl::tree_settings, except empty_settings_t.
// Use a named namespace so internal-linkage unused-variable warnings do not fire on their constants.
namespace test_joblet_tree_settings_cases
{
	struct not_derived_settings_t
	{
		static constexpr bool k_free_entry_release_cache = true;
		static constexpr bool k_free_entry_cache_by_pointer = true;
		static constexpr bool k_defer_cached_leaf_clear = true;
		static constexpr bool k_split_drain = true;
		static constexpr bool k_relaxed_priority_walk = true;
		static constexpr bool k_validate_context = true;
		static constexpr uint32_t k_boost_spilled_first_period = 4;
		static constexpr uint32_t k_starved_removal_period = 0;
		static constexpr bool k_joblet_tags = false;
		static constexpr bool k_idle_wake = false;
		static constexpr uint32_t k_num_leaf_nodes_per_subtree = 64;
		static constexpr uint32_t k_num_joblets_per_leaf_node = 64;
	};

	struct int_setting_t : joblet_tree_settings_t
	{
		static constexpr int k_split_drain = 0;
	};

	struct signed_period_t : joblet_tree_settings_t
	{
		static constexpr int32_t k_boost_spilled_first_period = 4;
	};

	struct mutable_setting_t : joblet_tree_settings_t
	{
		static inline bool k_defer_cached_leaf_clear = false;
	};

	struct function_setting_t : joblet_tree_settings_t
	{
		static constexpr bool k_validate_context() { return false; }
	};

	struct zero_period_t : joblet_tree_settings_t
	{
		static constexpr uint32_t k_boost_spilled_first_period = 0;
	};

	struct signed_starved_period_t : joblet_tree_settings_t
	{
		static constexpr int32_t k_starved_removal_period = 16;
	};

	struct int_tags_t : joblet_tree_settings_t
	{
		static constexpr int k_joblet_tags = 1;
	};

	struct int_idle_wake_t : joblet_tree_settings_t
	{
		static constexpr int k_idle_wake = 1;
	};

	struct signed_leaf_count_t : joblet_tree_settings_t
	{
		static constexpr int32_t k_num_leaf_nodes_per_subtree = 8;
	};

	struct zero_leaf_count_t : joblet_tree_settings_t
	{
		static constexpr uint32_t k_num_leaf_nodes_per_subtree = 0;
	};

	struct non_power_of_two_leaf_count_t : joblet_tree_settings_t
	{
		static constexpr uint32_t k_num_leaf_nodes_per_subtree = 6;
	};

	struct too_many_leaves_t : joblet_tree_settings_t
	{
		static constexpr uint32_t k_num_leaf_nodes_per_subtree = 128;
	};

	struct signed_leaf_entries_t : joblet_tree_settings_t
	{
		static constexpr int32_t k_num_joblets_per_leaf_node = 8;
	};

	struct zero_leaf_entries_t : joblet_tree_settings_t
	{
		static constexpr uint32_t k_num_joblets_per_leaf_node = 0;
	};

	struct non_power_of_two_leaf_entries_t : joblet_tree_settings_t
	{
		static constexpr uint32_t k_num_joblets_per_leaf_node = 6;
	};

	struct too_many_leaf_entries_t : joblet_tree_settings_t
	{
		static constexpr uint32_t k_num_joblets_per_leaf_node = 128;
	};

	struct private_base_t : private joblet_tree_settings_t
	{
	};

	struct empty_settings_t : joblet_tree_settings_t
	{
	};
}

namespace
{
	// Inverts every non-API boolean setting and changes the boost period.
	// k_starved_removal_period stays 0 because these tests check strict priority order.
	// k_joblet_tags and k_idle_wake stay false because they change the add/try_remove API types.
	// Dedicated test files cover those three settings.
	struct flipped_settings_t : joblet_tree_settings_t
	{
		static constexpr bool k_free_entry_release_cache = !joblet_tree_settings_t::k_free_entry_release_cache;
		static constexpr bool k_free_entry_cache_by_pointer = !joblet_tree_settings_t::k_free_entry_cache_by_pointer;
		static constexpr bool k_defer_cached_leaf_clear = !joblet_tree_settings_t::k_defer_cached_leaf_clear;
		static constexpr bool k_split_drain = !joblet_tree_settings_t::k_split_drain;
		static constexpr bool k_relaxed_priority_walk = !joblet_tree_settings_t::k_relaxed_priority_walk;
		static constexpr bool k_validate_context = !joblet_tree_settings_t::k_validate_context;
		static constexpr uint32_t k_boost_spilled_first_period = joblet_tree_settings_t::k_boost_spilled_first_period + 1;
	};

	namespace cases = test_joblet_tree_settings_cases;

	using default_tree_t = joblet_tree_t<4>;
	using default_context_t = default_tree_t::thread_context_t;
	using default_boost_context_t = default_tree_t::boost_context_t;

	using flipped_tree_t = joblet_tree_t<4, flipped_settings_t>;
	using flipped_context_t = flipped_tree_t::thread_context_t;
	using flipped_boost_context_t = flipped_tree_t::boost_context_t;

	struct idle_wake_settings_t : joblet_tree_settings_t
	{
		static constexpr bool k_idle_wake = true;
	};

	using idle_wake_tree_t = joblet_tree_t<4, idle_wake_settings_t>;
	using idle_wake_context_t = idle_wake_tree_t::thread_context_t;

	template<uint32_t num_leaves>
	struct leaf_count_settings_t : joblet_tree_settings_t
	{
		static constexpr uint32_t k_num_leaf_nodes_per_subtree = num_leaves;
	};

	template<uint32_t num_entries>
	struct leaf_entries_settings_t : joblet_tree_settings_t
	{
		static constexpr uint32_t k_num_joblets_per_leaf_node = num_entries;
	};

	using small_leaf_tree_t = joblet_tree_t<4, leaf_count_settings_t<8>>;
	using tiny_entry_tree_t = joblet_tree_t<4, leaf_entries_settings_t<2>>;

	// Default template arguments must match joblet_tree_settings_t explicitly.
	static_assert(std::is_same_v<default_tree_t, joblet_tree_t<4, joblet_tree_settings_t>>);
	static_assert(std::is_same_v<default_context_t, joblet_thread_context_t<4>>);
	static_assert(std::is_same_v<default_boost_context_t, joblet_boost_context_t<4>>);
	static_assert(std::is_same_v<default_tree_t::settings_type, joblet_tree_settings_t>);
	static_assert(std::is_same_v<flipped_tree_t::settings_type, flipped_settings_t>);

	// Valid settings structs: defaults, flipped flags, idle wake, empty subclass, and powers of 2 from 1 to 64.
	static_assert(joblet_impl::tree_settings<joblet_tree_settings_t>);
	static_assert(joblet_impl::tree_settings<flipped_settings_t>);
	static_assert(joblet_impl::tree_settings<idle_wake_settings_t>);
	static_assert(joblet_impl::tree_settings<cases::empty_settings_t>);
	static_assert(joblet_impl::tree_settings<leaf_count_settings_t<1>>);
	static_assert(joblet_impl::tree_settings<leaf_count_settings_t<2>>);
	static_assert(joblet_impl::tree_settings<leaf_count_settings_t<4>>);
	static_assert(joblet_impl::tree_settings<leaf_count_settings_t<8>>);
	static_assert(joblet_impl::tree_settings<leaf_count_settings_t<16>>);
	static_assert(joblet_impl::tree_settings<leaf_count_settings_t<32>>);
	static_assert(joblet_impl::tree_settings<leaf_count_settings_t<64>>);
	static_assert(joblet_impl::tree_settings<leaf_entries_settings_t<1>>);
	static_assert(joblet_impl::tree_settings<leaf_entries_settings_t<2>>);
	static_assert(joblet_impl::tree_settings<leaf_entries_settings_t<4>>);
	static_assert(joblet_impl::tree_settings<leaf_entries_settings_t<8>>);
	static_assert(joblet_impl::tree_settings<leaf_entries_settings_t<16>>);
	static_assert(joblet_impl::tree_settings<leaf_entries_settings_t<32>>);
	static_assert(joblet_impl::tree_settings<leaf_entries_settings_t<64>>);

	// Invalid settings structs: missing or private base, wrong types, non-constexpr members, and out-of-range counts.
	static_assert(!joblet_impl::tree_settings<cases::not_derived_settings_t>);
	static_assert(!joblet_impl::tree_settings<cases::int_setting_t>);
	static_assert(!joblet_impl::tree_settings<cases::signed_period_t>);
	static_assert(!joblet_impl::tree_settings<cases::mutable_setting_t>);
	static_assert(!joblet_impl::tree_settings<cases::function_setting_t>);
	static_assert(!joblet_impl::tree_settings<cases::zero_period_t>);
	static_assert(!joblet_impl::tree_settings<cases::signed_starved_period_t>);
	static_assert(!joblet_impl::tree_settings<cases::int_tags_t>);
	static_assert(!joblet_impl::tree_settings<cases::int_idle_wake_t>);
	static_assert(!joblet_impl::tree_settings<cases::signed_leaf_count_t>);
	static_assert(!joblet_impl::tree_settings<cases::zero_leaf_count_t>);
	static_assert(!joblet_impl::tree_settings<cases::non_power_of_two_leaf_count_t>);
	static_assert(!joblet_impl::tree_settings<cases::too_many_leaves_t>);
	static_assert(!joblet_impl::tree_settings<cases::signed_leaf_entries_t>);
	static_assert(!joblet_impl::tree_settings<cases::zero_leaf_entries_t>);
	static_assert(!joblet_impl::tree_settings<cases::non_power_of_two_leaf_entries_t>);
	static_assert(!joblet_impl::tree_settings<cases::too_many_leaf_entries_t>);
	static_assert(!joblet_impl::tree_settings<cases::private_base_t>);
	static_assert(!joblet_impl::tree_settings<int>);

	static_assert(std::is_same_v<default_tree_t::add_result_t, void>);
	static_assert(std::is_same_v<idle_wake_tree_t::add_result_t, joblet_idle_mask_t>);

	// Stats depend only on the priority count, so trees with different settings share one stats type.
	static_assert(std::is_same_v<default_tree_t::tree_stats_t, flipped_tree_t::tree_stats_t>);
	static_assert(std::is_same_v<default_tree_t::tree_stats_t, small_leaf_tree_t::tree_stats_t>);
	static_assert(std::is_same_v<default_tree_t::tree_stats_t, tiny_entry_tree_t::tree_stats_t>);

	// Distinct settings produce distinct tree and context types.
	static_assert(!std::is_same_v<default_tree_t, flipped_tree_t>);
	static_assert(!std::is_same_v<default_context_t, flipped_context_t>);
	static_assert(!std::is_same_v<default_boost_context_t, flipped_boost_context_t>);
	static_assert(!std::is_same_v<default_tree_t, small_leaf_tree_t>);
	static_assert(!std::is_same_v<default_tree_t, tiny_entry_tree_t>);

	// Boolean flags preserve capacity and context size; leaf and entry counts scale capacity.
	static_assert(default_tree_t::k_num_joblets_per_subtree == flipped_tree_t::k_num_joblets_per_subtree);
	static_assert(small_leaf_tree_t::k_num_leaf_nodes_per_subtree == 8);
	static_assert(small_leaf_tree_t::k_num_joblets_per_subtree == 512);
	static_assert(tiny_entry_tree_t::k_num_joblets_per_leaf_node == 2);
	static_assert(tiny_entry_tree_t::k_num_joblets_per_subtree == 128);
	static_assert(small_leaf_tree_t::calculate_size(64) < default_tree_t::calculate_size(64));
	static_assert(sizeof(default_context_t) == k_false_sharing_size);
	static_assert(sizeof(flipped_context_t) == k_false_sharing_size);

	// SFINAE-friendly traits that test whether a context type binds to a tree type.
	template<class tree_type, class context_type>
	inline constexpr bool k_can_add = requires(tree_type& tree, context_type& context, joblet_t& joblet)
	{
		tree.add(context, joblet, 0u);
	};

	template<class tree_type, class context_type>
	inline constexpr bool k_can_add_batch = requires(tree_type& tree, context_type& context, joblet_t* const* joblets)
	{
		tree.add(context, joblets, 1u, 0u);
	};

	template<class tree_type, class context_type>
	inline constexpr bool k_can_remove = requires(tree_type& tree, context_type& context)
	{
		tree.try_remove(context);
	};

	template<class tree_type, class context_type>
	inline constexpr bool k_can_bind = requires(tree_type& tree, context_type& context)
	{
		context.initialize(tree);
	};

	template<class tree_type, class context_type>
	inline constexpr bool k_can_boost = requires(tree_type& tree, context_type& context)
	{
		tree.boost_n(context, 1u);
	};

	// Contexts must compile with their matching tree type.
	static_assert(k_can_add<default_tree_t, default_context_t>);
	static_assert(k_can_add_batch<default_tree_t, default_context_t>);
	static_assert(k_can_remove<default_tree_t, default_context_t>);
	static_assert(k_can_bind<default_tree_t, default_context_t>);
	static_assert(k_can_boost<default_tree_t, default_boost_context_t>);
	static_assert(k_can_add<flipped_tree_t, flipped_context_t>);
	static_assert(k_can_add_batch<flipped_tree_t, flipped_context_t>);
	static_assert(k_can_remove<flipped_tree_t, flipped_context_t>);
	static_assert(k_can_bind<flipped_tree_t, flipped_context_t>);
	static_assert(k_can_boost<flipped_tree_t, flipped_boost_context_t>);

	// Contexts must not compile with a tree of different settings.
	static_assert(!k_can_add<default_tree_t, flipped_context_t>);
	static_assert(!k_can_add_batch<default_tree_t, flipped_context_t>);
	static_assert(!k_can_remove<default_tree_t, flipped_context_t>);
	static_assert(!k_can_bind<default_tree_t, flipped_context_t>);
	static_assert(!k_can_boost<default_tree_t, flipped_boost_context_t>);
	static_assert(!k_can_add<flipped_tree_t, default_context_t>);
	static_assert(!k_can_add_batch<flipped_tree_t, default_context_t>);
	static_assert(!k_can_remove<flipped_tree_t, default_context_t>);
	static_assert(!k_can_bind<flipped_tree_t, default_context_t>);
	static_assert(!k_can_boost<flipped_tree_t, default_boost_context_t>);

	// Thread contexts and boost contexts are not interchangeable.
	static_assert(!k_can_boost<default_tree_t, default_context_t>);
	static_assert(!k_can_add<default_tree_t, default_boost_context_t>);

	// Idle-wake APIs exist only when k_idle_wake is true and reject mismatched contexts or raw uint64_t masks.
	template<class tree_type, class context_type>
	inline constexpr bool k_can_announce_idle = requires(tree_type& tree, const context_type& context)
	{
		tree.announce_idle(context);
	};

	template<class tree_type, class context_type>
	inline constexpr bool k_can_cancel_idle = requires(tree_type& tree, const context_type& context)
	{
		tree.cancel_idle(context);
	};

	template<class tree_type>
	inline constexpr bool k_can_claim_idle_worker = requires(tree_type& tree, joblet_idle_mask_t mask)
	{
		tree.claim_idle_worker(mask);
	};

	template<class tree_type>
	inline constexpr bool k_can_claim_raw_mask = requires(tree_type& tree, uint64_t mask)
	{
		tree.claim_idle_worker(mask);
	};

	template<class tree_type>
	inline constexpr bool k_can_get_idle_mask = requires(const tree_type& tree)
	{
		tree.get_idle_mask();
	};

	static_assert(!k_can_announce_idle<default_tree_t, default_context_t>);
	static_assert(!k_can_cancel_idle<default_tree_t, default_context_t>);
	static_assert(!k_can_claim_idle_worker<default_tree_t>);
	static_assert(!k_can_get_idle_mask<default_tree_t>);

	static_assert(k_can_announce_idle<idle_wake_tree_t, idle_wake_context_t>);
	static_assert(k_can_cancel_idle<idle_wake_tree_t, idle_wake_context_t>);
	static_assert(k_can_claim_idle_worker<idle_wake_tree_t>);
	static_assert(!k_can_claim_raw_mask<idle_wake_tree_t>);
	static_assert(k_can_get_idle_mask<idle_wake_tree_t>);

	static_assert(!k_can_announce_idle<idle_wake_tree_t, default_context_t>);
	static_assert(!k_can_cancel_idle<idle_wake_tree_t, default_context_t>);

	// Exercises normal add and strict-order removal across two subtrees and verifies entry conservation.
	template<class tree_type>
	static void add_and_remove_every_joblet()
	{
		static constexpr uint32_t k_num_joblets_per_priority = 200;
		static constexpr uint32_t k_num_priorities = tree_type::k_num_priorities;
		static constexpr uint32_t k_num_joblets = k_num_joblets_per_priority * k_num_priorities;

		tree_type tree(2);

		typename tree_type::thread_context_t context(tree);
		typename tree_type::thread_context_t other_context(tree);

		REQUIRE(context.is_valid());
		REQUIRE(other_context.is_valid());

		std::vector<joblet_t> joblets(k_num_joblets);

		// Add lowest priorities first so FIFO order fails the priority check.
		// Use other_context for priority 0 so the test also crosses subtrees.
		for (uint32_t priority = k_num_priorities; priority-- > 0; )
		{
			typename tree_type::thread_context_t& adding_context = priority == 0 ? other_context : context;

			for (uint32_t i = 0; i < k_num_joblets_per_priority; ++i)
				tree.add(adding_context, joblets[priority * k_num_joblets_per_priority + i], priority);
		}

		context.flush();
		other_context.flush();

		typename tree_type::tree_stats_t stats = tree.get_stats();

		CHECK(stats.num_total_joblets == k_num_joblets);
		CHECK(stats.num_free_entries + stats.num_total_joblets - stats.num_spilled_joblets == 2 * tree_type::k_num_joblets_per_subtree);

		std::vector<uint8_t> seen(k_num_joblets, 0);
		uint32_t num_removed = 0;
		uint32_t num_out_of_order = 0;
		uint32_t least_important_so_far = 0;

		while (joblet_t* joblet = tree.try_remove(context))
		{
			const std::ptrdiff_t index = joblet - joblets.data();

			REQUIRE(index >= 0);
			REQUIRE(index < std::ptrdiff_t(k_num_joblets));
			CHECK(seen[size_t(index)] == 0);
			seen[size_t(index)] = 1;

			const uint32_t priority = uint32_t(index) / k_num_joblets_per_priority;

			if (priority < least_important_so_far)
				++num_out_of_order;
			else
				least_important_so_far = priority;

			++num_removed;
		}

		CHECK(num_removed == k_num_joblets);
		CHECK(num_out_of_order == 0);

		context.flush();
		other_context.flush();

		stats = tree.get_stats();

		CHECK(stats.num_total_joblets == 0);
		CHECK(stats.num_free_entries == 2 * tree_type::k_num_joblets_per_subtree);
	}

	// Overflows one subtree into spill lists, boosts low-priority work, and verifies every joblet drains.
	template<class tree_type>
	static void boost_and_remove_every_joblet()
	{
		static constexpr uint32_t k_num_spilled_joblets = 64;
		static constexpr uint32_t k_num_joblets = tree_type::k_num_joblets_per_subtree + k_num_spilled_joblets;
		static constexpr uint32_t k_low = tree_type::k_num_priorities - 1;

		tree_type tree(1);

		typename tree_type::thread_context_t context(tree);
		typename tree_type::boost_context_t boost_context(tree);

		REQUIRE(context.is_valid());
		REQUIRE(boost_context.is_valid());

		std::vector<joblet_t> joblets(k_num_joblets + 1);

		for (uint32_t i = 0; i < k_num_joblets; ++i)
			tree.add(context, joblets[i], k_low);

		// Add one priority 0 joblet so boost_n treats low-priority work as starved.
		tree.add(context, joblets[k_num_joblets], 0);

		CHECK(tree.get_stats().num_spilled_joblets > 0);

		// Call boost_n more times than either boost period so both trees reach the spill lists.
		uint32_t num_boosted = 0;
		for (uint32_t call = 0; call < 8; ++call)
			num_boosted += tree.boost_n(boost_context, 16);

		CHECK(num_boosted > 0);

		uint32_t num_removed = 0;
		while (tree.try_remove(context) != nullptr)
			++num_removed;

		CHECK(num_removed == k_num_joblets + 1);

		context.flush();

		const typename tree_type::tree_stats_t stats = tree.get_stats();

		CHECK(stats.num_total_joblets == 0);
		CHECK(stats.num_spilled_joblets == 0);
		CHECK(stats.num_free_entries == tree_type::k_num_joblets_per_subtree);
	}
}

TEST_CASE("tree with default settings adds and removes", "[joblet_tree_settings][unit]")
{
	add_and_remove_every_joblet<default_tree_t>();
}

TEST_CASE("tree with every setting flipped adds and removes", "[joblet_tree_settings][unit]")
{
	add_and_remove_every_joblet<flipped_tree_t>();
}

TEST_CASE("tree with default settings boosts", "[joblet_tree_settings][unit]")
{
	boost_and_remove_every_joblet<default_tree_t>();
}

TEST_CASE("tree with every setting flipped boosts", "[joblet_tree_settings][unit]")
{
	boost_and_remove_every_joblet<flipped_tree_t>();
}

TEST_CASE("two trees with different settings work side by side", "[joblet_tree_settings][unit]")
{
	// Both tree types and contexts live side by side with independent state and definitions.
	default_tree_t default_tree(1);
	flipped_tree_t flipped_tree(1);

	default_context_t default_context(default_tree);
	flipped_context_t flipped_context(flipped_tree);

	REQUIRE(default_context.is_valid());
	REQUIRE(flipped_context.is_valid());

	joblet_t default_joblet;
	joblet_t flipped_joblet;

	default_tree.add(default_context, default_joblet, 1);
	flipped_tree.add(flipped_context, flipped_joblet, 2);

	CHECK(default_tree.get_stats().num_total_joblets == 1);
	CHECK(flipped_tree.get_stats().num_total_joblets == 1);

	CHECK(flipped_tree.try_remove(flipped_context) == &flipped_joblet);
	CHECK(flipped_tree.try_remove(flipped_context) == nullptr);
	CHECK(default_tree.try_remove(default_context) == &default_joblet);
	CHECK(default_tree.try_remove(default_context) == nullptr);

	default_context.flush();
	flipped_context.flush();
}
