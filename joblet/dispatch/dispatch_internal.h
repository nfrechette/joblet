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

// This header defines the internal interface between the portable, fast, and selection translation
// units of joblet::dispatch. It omits joblet/joblet_tree.h so dispatch_select.cpp compiles no tree
// code. joblet/joblet_tree_settings.h provides the forward declarations without tree implementations.

#include "joblet/joblet_dispatch.h"
#include "joblet/joblet_tree_settings.h"

namespace joblet
{
	namespace joblet_impl
	{
		// Each ISA translation unit defines these tables with constinit for both topologies.
		extern const joblet_dispatch_table_t k_portable_dispatch_table;
		extern const joblet_dispatch_table_t k_fast_dispatch_table;
		extern const joblet_dispatch_table_t k_portable_multi_domain_dispatch_table;
		extern const joblet_dispatch_table_t k_fast_multi_domain_dispatch_table;

		// Wraps every entry point of one tree_t. If tree_t uses a settings struct in an anonymous
		// namespace, every wrapper gets internal linkage and exports no weak symbol.
		template<class tree_t>
		struct dispatch_entry_points_t
		{
			using thread_context_t = typename tree_t::thread_context_t;
			using boost_context_t = typename tree_t::boost_context_t;

			static size_t calculate_tree_size(uint32_t num_subtrees) { return tree_t::calculate_size(num_subtrees); }
			static void* make_tree(void* buffer, size_t buffer_size, uint32_t num_subtrees) { return tree_t::make(buffer, buffer_size, num_subtrees); }
			static void destroy_tree(void* tree) { tree_t::destroy(static_cast<tree_t*>(tree)); }
			static bool is_tree_valid(const void* tree) { return static_cast<const tree_t*>(tree)->is_valid(); }
			static bool contains(const void* tree, uint32_t priority_mask) { return static_cast<const tree_t*>(tree)->contains(priority_mask); }
			static bool empty(const void* tree) { return static_cast<const tree_t*>(tree)->empty(); }
			static bool contains_below(const void* tree, uint32_t priority) { return static_cast<const tree_t*>(tree)->contains_below(priority); }
			static joblet_dispatch_stats_t get_stats(const void* tree) { return static_cast<const tree_t*>(tree)->get_stats(); }

			// Multi-domain only. The compiler instantiates class template members on demand, so
			// these wrappers compile only when tree_t provides the domain overloads.
			static size_t calculate_tree_size_for_domains(const uint32_t* domain_sizes, uint32_t num_domains)
			{
				return tree_t::calculate_size(domain_sizes, num_domains);
			}

			static void* make_tree_for_domains(void* buffer, size_t buffer_size, const uint32_t* domain_sizes, uint32_t num_domains)
			{
				return tree_t::make(buffer, buffer_size, domain_sizes, num_domains);
			}

			static void construct_thread_context(void* storage) { new (storage) thread_context_t(); }
			static void destroy_thread_context(void* context) { static_cast<thread_context_t*>(context)->~thread_context_t(); }

			static bool initialize_thread_context(void* context, void* tree)
			{
				return static_cast<thread_context_t*>(context)->initialize(*static_cast<tree_t*>(tree));
			}

			static bool initialize_thread_context_at(void* context, void* tree, uint32_t subtree_index)
			{
				return static_cast<thread_context_t*>(context)->initialize(*static_cast<tree_t*>(tree), subtree_index);
			}

			static bool is_thread_context_valid(const void* context)
			{
				return static_cast<const thread_context_t*>(context)->is_valid();
			}

			static void flush_thread_context(void* context)
			{
				static_cast<thread_context_t*>(context)->flush();
			}

			static void construct_boost_context(void* storage) { new (storage) boost_context_t(); }
			static void destroy_boost_context(void* context) { static_cast<boost_context_t*>(context)->~boost_context_t(); }

			static bool initialize_boost_context(void* context, void* tree)
			{
				return static_cast<boost_context_t*>(context)->initialize(*static_cast<tree_t*>(tree));
			}

			static bool is_boost_context_valid(const void* context)
			{
				return static_cast<const boost_context_t*>(context)->is_valid();
			}

			static void add(void* tree, void* context, joblet_t& joblet, uint32_t priority)
			{
				static_cast<tree_t*>(tree)->add(*static_cast<thread_context_t*>(context), joblet, priority);
			}

			static void add_batch(void* tree, void* context, joblet_t* const* joblets, uint32_t count, uint32_t priority)
			{
				static_cast<tree_t*>(tree)->add(*static_cast<thread_context_t*>(context), joblets, count, priority);
			}

			static joblet_t* try_remove(void* tree, void* context)
			{
				return static_cast<tree_t*>(tree)->try_remove(*static_cast<thread_context_t*>(context));
			}

			static joblet_t* try_remove_masked(void* tree, void* context, uint32_t priority_mask, uint64_t steal_mask)
			{
				return static_cast<tree_t*>(tree)->try_remove(*static_cast<thread_context_t*>(context), priority_mask, steal_mask);
			}

			static joblet_t* try_remove_final(void* tree, void* context, uint32_t priority_mask, uint64_t steal_mask)
			{
				return static_cast<tree_t*>(tree)->try_remove_final(*static_cast<thread_context_t*>(context), priority_mask, steal_mask);
			}

			static uint32_t boost_n(void* tree, void* boost_context, uint32_t num_joblets)
			{
				return static_cast<tree_t*>(tree)->boost_n(*static_cast<boost_context_t*>(boost_context), num_joblets);
			}
		};

		// Builds the constant dispatch table for one tree_t and its required CPU features.
		template<class tree_t>
		constexpr joblet_dispatch_table_t make_dispatch_table(const char* name, joblet_cpu_features_t required_features)
		{
			using entry_points_t = dispatch_entry_points_t<tree_t>;
			using thread_context_t = typename entry_points_t::thread_context_t;
			using boost_context_t = typename entry_points_t::boost_context_t;

			constexpr bool k_has_domains = k_is_multi_domain<typename tree_t::settings_type>;

			joblet_dispatch_table_t table{
				name,
				required_features,
				k_has_domains ? joblet_dispatch_topology_t::multi_domain : joblet_dispatch_topology_t::single_domain,
				tree_t::k_max_subtrees,
				tree_t::k_buffer_alignment,
				sizeof(thread_context_t),
				alignof(thread_context_t),
				sizeof(boost_context_t),
				alignof(boost_context_t),
				&entry_points_t::calculate_tree_size,
				&entry_points_t::make_tree,
				&entry_points_t::destroy_tree,
				&entry_points_t::is_tree_valid,
				&entry_points_t::contains,
				&entry_points_t::empty,
				&entry_points_t::contains_below,
				&entry_points_t::get_stats,
				nullptr,
				nullptr,
				&entry_points_t::construct_thread_context,
				&entry_points_t::destroy_thread_context,
				&entry_points_t::initialize_thread_context,
				&entry_points_t::initialize_thread_context_at,
				&entry_points_t::is_thread_context_valid,
				&entry_points_t::flush_thread_context,
				&entry_points_t::construct_boost_context,
				&entry_points_t::destroy_boost_context,
				&entry_points_t::initialize_boost_context,
				&entry_points_t::is_boost_context_valid,
				&entry_points_t::add,
				&entry_points_t::add_batch,
				&entry_points_t::try_remove,
				&entry_points_t::try_remove_masked,
				&entry_points_t::try_remove_final,
				&entry_points_t::boost_n,
			};

			if constexpr (k_has_domains)
			{
				table.calculate_tree_size_for_domains = &entry_points_t::calculate_tree_size_for_domains;
				table.make_tree_for_domains = &entry_points_t::make_tree_for_domains;
			}

			return table;
		}
	}
}

namespace
{
	// CPU features that the compiler flags of the current translation unit require.
	// An anonymous namespace lets each translation unit evaluate its own macros without
	// an ODR violation.
	constexpr joblet::joblet_cpu_features_t k_joblet_compiled_cpu_features = {
#if defined(__ARM_FEATURE_ATOMICS)
		true,
#else
		false,
#endif
#if defined(__ARM_FEATURE_RCPC)
		true,
#else
		false,
#endif
#if (defined(__x86_64__) || defined(_M_X64)) && defined(__AVX2__)
		true,
#else
		false,
#endif
	};
}
