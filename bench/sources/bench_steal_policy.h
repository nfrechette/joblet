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

// Steal policies that callers build on the steal mask of masked try_remove.
// bm_task_graph_steal, bm_fork_join_steal, and bm_fairness_steal share this header
// so every row measures the same policies under the same names.
//
// The tree does not know the hardware topology, so the caller defines each policy.
// steal_setup_t holds the masks of each worker from the narrowest tier to the widest.
// masked_joblet_scheduler_t widens a worker mask when try_remove misses.
// See docs/details/steal_order_policies.md and docs/benchmarks/task_graph.md.

#include "bench_graph_workload.h"
#include "bench_utils.h"

#if defined(_MSC_VER)
	#include <intrin.h>
#elif defined(__x86_64__)
	#include <x86intrin.h>
#endif

#include <chrono>
#include <cstdint>
#include <type_traits>
#include <vector>

namespace joblet_bench
{
	// Maximum tier count for a policy: own core, shared L3, then all subtrees.
	static constexpr uint32_t k_max_steal_tiers = 3;

	// Per-worker steal masks from the narrowest tier to the widest.
	// widen_after sets the threshold to widen by one tier, in consecutive misses or cycle-counter ticks.
	// The benchmark builds this setup once per row outside the timed window.
	struct steal_setup_t
	{
		std::vector<uint64_t> steal_masks;		// num_threads * k_max_steal_tiers
		uint32_t num_tiers = 1;
		uint64_t widen_after = 0;
	};

	// Policy selector for steal rows.
	// none calls default try_remove as the control. All other arms call masked try_remove, so
	// compare tiered arms against every_subtree. On Zen+, the masked walk matches the default on
	// a hit and adds 0.24ns on a miss.
	enum class steal_arm_t : uint32_t
	{
		none = 0,					// default try_remove(context)
		every_subtree = 1,			// masked try_remove over all subtrees
		own_subtree = 2,			// masked try_remove with steal mask 0
		own_then_every = 3,			// mask 0, then all subtrees after widen consecutive misses
		topology = 4,				// sibling core thread, then L3, then all subtrees after widen misses each
		own_then_every_timed = 5,	// mask 0, then all subtrees after widen ns of misses
		topology_timed = 6,			// topology tiers, each after widen ns of misses
		topology_timed_urgent = 7,	// topology_timed after a full-width call for urgent priorities
		topology_timed_periodic = 8,	// topology_timed with a full-width call every k_full_width_period calls
	};

	inline bool is_timed_steal_arm(steal_arm_t arm)
	{
		return arm == steal_arm_t::own_then_every_timed || arm == steal_arm_t::topology_timed
			|| arm == steal_arm_t::topology_timed_urgent || arm == steal_arm_t::topology_timed_periodic;
	}

	// Hardware counter for timed steal policies: TSC on x86-64 and virtual counter on AArch64.
	// The OS clock costs more than a try_remove miss, so timed policies compare raw counter ticks
	// against a precomputed threshold, as Silk does.
	inline uint64_t read_cycle_counter()
	{
#if defined(_M_X64) || defined(__x86_64__)
		return __rdtsc();
#elif defined(_M_ARM64)
		return uint64_t(_ReadStatusReg(ARM64_CNTVCT));
#elif defined(__aarch64__)
		uint64_t value;
		__asm__ volatile("mrs %0, cntvct_el0" : "=r"(value));
		return value;
#else
		return uint64_t(bench_clock_t::now().time_since_epoch().count());
#endif
	}

	// Measures read_cycle_counter ticks per nanosecond once against bench_clock_t.
	// Zen+ has an invariant TSC at one rate across all cores, so one calibration serves every worker.
	inline double cycle_counter_ticks_per_ns()
	{
		static const double ticks_per_ns = []()
		{
			const bench_clock_t::time_point start_time = bench_clock_t::now();
			const uint64_t start_ticks = read_cycle_counter();

			bench_clock_t::time_point end_time = start_time;
			while (end_time - start_time < std::chrono::milliseconds(20))
				end_time = bench_clock_t::now();

			const uint64_t end_ticks = read_cycle_counter();
			const double elapsed_ns = double(std::chrono::duration_cast<std::chrono::nanoseconds>(end_time - start_time).count());

			return double(end_ticks - start_ticks) / elapsed_ns;
		}();

		return ticks_per_ns;
	}

	// Builds per-worker steal masks for one arm.
	// widen is a miss count for count-based arms or nanoseconds for timed arms, converted to ticks
	// here outside the timed window. Returns false and skips the row when the platform lacks the
	// topology data that the arm needs. Worker i owns subtree i, so mask bits index workers and subtrees.
	inline bool build_steal_setup(benchmark::State& state, steal_arm_t arm, uint64_t widen, uint32_t num_threads, steal_setup_t& steal_setup)
	{
		steal_setup.steal_masks.assign(size_t(num_threads) * k_max_steal_tiers, tree_t::k_all_subtrees_mask);
		steal_setup.widen_after = is_timed_steal_arm(arm) ? uint64_t(double(widen) * cycle_counter_ticks_per_ns() + 0.5) : widen;

		for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
		{
			uint64_t* masks = &steal_setup.steal_masks[thread_index * k_max_steal_tiers];

			switch (arm)
			{
			case steal_arm_t::none:
			case steal_arm_t::every_subtree:
				steal_setup.num_tiers = 1;
				break;
			case steal_arm_t::own_subtree:
				steal_setup.num_tiers = 1;
				masks[0] = 0;
				break;
			case steal_arm_t::own_then_every:
			case steal_arm_t::own_then_every_timed:
				steal_setup.num_tiers = 2;
				masks[0] = 0;
				break;
			case steal_arm_t::topology:
			case steal_arm_t::topology_timed:
			default:
			{
#if defined(_WIN32)
				// Worker i runs on the logical processor from windows_pin_order; see pin_bench_thread.
				// Each tier includes all other workers that share a physical core or L3 cache with worker i.
				const std::vector<uint32_t>& order = windows_pin_order();
				const uint32_t processor = order[thread_index % uint32_t(order.size())];

				const auto shared_mask = [&](const std::vector<uint64_t>& domains)
				{
					uint64_t subtree_mask = 0;

					for (uint64_t domain : domains)
					{
						if (((domain >> processor) & 1) == 0)
							continue;

						for (uint32_t other_index = 0; other_index < num_threads; ++other_index)
						{
							const uint32_t other_processor = order[other_index % uint32_t(order.size())];

							if (other_index != thread_index && ((domain >> other_processor) & 1) != 0)
								subtree_mask |= 1ULL << other_index;
						}
					}

					return subtree_mask;
				};

				steal_setup.num_tiers = 3;
				masks[0] = shared_mask(windows_physical_core_masks());
				masks[1] = masks[0] | shared_mask(windows_l3_cache_masks());
#else
				state.SkipWithError("The topology column needs the pin order of Windows");
				return false;
#endif
				break;
			}
			}
		}

		(void)state;
		return true;
	}

	// Scheduler policy that wraps masked try_remove over all priorities.
	// A hit resets the worker to tier 0; consecutive misses widen the mask by one tier so a worker
	// steals from near subtrees first. A reset on a hit does not hide higher-priority work outside
	// the tier because masked try_remove checks higher priorities first; see bm_priority_latency_steal.
	//
	// is_timed selects the widen rule at compile time so count-based arms omit counter reads.
	// False counts consecutive misses; true compares cycle-counter ticks since the first miss or
	// last widen against widen_after, as Silk does.
	template<bool is_timed>
	struct masked_joblet_scheduler_t
	{
		tree_t& tree;
		thread_context_t& context;
		const uint64_t* steal_masks;
		uint32_t num_tiers;
		uint64_t widen_after;
		uint32_t tier = 0;
		uint32_t num_misses = 0;
		uint64_t wait_start_ticks = 0;

		joblet_t* try_acquire()
		{
			joblet_t* joblet = tree.try_remove(context, tree_t::k_all_priorities_mask, steal_masks[tier]);

			if (joblet != nullptr)
			{
				tier = 0;
				num_misses = 0;
				return joblet;
			}

			if constexpr (is_timed)
			{
				const uint64_t now_ticks = read_cycle_counter();

				// Start the wait timer on the first miss.
				if (num_misses++ == 0)
				{
					wait_start_ticks = now_ticks;
				}
				else if (now_ticks - wait_start_ticks >= widen_after && tier + 1 < num_tiers)
				{
					++tier;
					wait_start_ticks = now_ticks;
				}
			}
			else
			{
				if (++num_misses >= widen_after && tier + 1 < num_tiers)
				{
					++tier;
					num_misses = 0;
				}
			}

			return nullptr;
		}

		void publish(joblet_t& joblet, joblet_priority_t priority) { tree.add(context, joblet, uint32_t(priority)); }

		void publish_batch(joblet_t* const* joblets, uint32_t count, joblet_priority_t priority)
		{
			tree.add(context, joblets, count, uint32_t(priority));
		}
	};

	// Priority mask for topology_timed_urgent: all priorities except the lowest.
	// This mask lets probes above background priority in bm_priority_latency_steal run first.
	static constexpr uint32_t k_urgent_priority_mask = tree_t::k_all_priorities_mask >> 1;

	// Interval in calls between full-width checks in topology_timed_periodic.
	static constexpr uint32_t k_full_width_period = 16;

	// Caller-side priority guards from before masked try_remove preserved priority order itself.
	// bm_priority_latency_steal keeps these arms to show the cost of caller-side workarounds;
	// see docs/graveyard/steal_policy_rejected_variants.md.
	//
	// urgent_first runs a full-width urgent try_remove before each tiered call.
	// periodic runs a full-width try_remove once every k_full_width_period calls.
	// This is a separate type so unguarded rows compile without extra branches or state.
	enum class priority_guard_t : uint32_t
	{
		urgent_first,
		periodic,
	};

	template<priority_guard_t guard>
	struct guarded_joblet_scheduler_t
	{
		masked_joblet_scheduler_t<true> inner;
		uint32_t num_calls = 0;

		joblet_t* try_acquire()
		{
			joblet_t* joblet = nullptr;

			if constexpr (guard == priority_guard_t::urgent_first)
			{
				joblet = inner.tree.try_remove(inner.context, k_urgent_priority_mask, tree_t::k_all_subtrees_mask);
			}
			else
			{
				if (++num_calls == k_full_width_period)
				{
					num_calls = 0;
					joblet = inner.tree.try_remove(inner.context, tree_t::k_all_priorities_mask, tree_t::k_all_subtrees_mask);
				}
			}

			if (joblet != nullptr)
			{
				inner.tier = 0;
				inner.num_misses = 0;
				return joblet;
			}

			return inner.try_acquire();
		}

		void publish(joblet_t& joblet, joblet_priority_t priority) { inner.publish(joblet, priority); }
	};

	// Builds the scheduler policy for one worker.
	// Unmasked arms return basic_joblet_scheduler_t so the control column matches the unmasked rows.
	// Templated on tree_type so bm_domain_ rows can use domain trees; masked arms require tree_t.
	template<bool is_masked, bool is_timed, class tree_type = tree_t>
	inline auto make_steal_policy(tree_type& tree, typename tree_type::thread_context_t& context, const steal_setup_t* steal_setup, uint32_t thread_index)
	{
		if constexpr (is_masked)
		{
			static_assert(std::is_same_v<tree_type, tree_t>, "the masked policies run over tree_t");
			return masked_joblet_scheduler_t<is_timed>{ tree, context, &steal_setup->steal_masks[thread_index * k_max_steal_tiers],
				steal_setup->num_tiers, steal_setup->widen_after };
		}
		else
		{
			(void)steal_setup;
			(void)thread_index;
			return basic_joblet_scheduler_t<tree_type>{ tree, context };
		}
	}

	// Builds a guarded scheduler policy for one worker over the topology_timed tiers.
	template<priority_guard_t guard>
	inline guarded_joblet_scheduler_t<guard> make_guarded_steal_policy(tree_t& tree, thread_context_t& context, const steal_setup_t* steal_setup, uint32_t thread_index)
	{
		return guarded_joblet_scheduler_t<guard>{ make_steal_policy<true, true>(tree, context, steal_setup, thread_index) };
	}

	// Registers the shared steal arms for one point on the caller's axes, and appends steal and widen.
	// 16 misses and 250ns matched the default arm most closely on steal-heavy shapes in bm_task_graph_steal.
	// Set include_own_subtree to false when all work starts in one subtree, where mask 0 starves other workers.
	inline void register_steal_columns(benchmark::internal::Benchmark* bench, std::vector<int64_t> args, bool include_own_subtree)
	{
		const auto add = [&](steal_arm_t arm, int64_t widen)
		{
			std::vector<int64_t> point = args;
			point.push_back(int64_t(arm));
			point.push_back(widen);
			bench->Args(point);
		};

		add(steal_arm_t::none, 0);
		add(steal_arm_t::every_subtree, 0);

		if (include_own_subtree)
			add(steal_arm_t::own_subtree, 0);

		add(steal_arm_t::own_then_every, 16);
		add(steal_arm_t::own_then_every_timed, 250);

#if defined(_WIN32)
		add(steal_arm_t::topology, 16);
		add(steal_arm_t::topology_timed, 250);
#endif
	}

	// Registers steal arms for workloads that own memory, with three widen durations.
	// Silk waits 1us before it steals from a sibling core thread. Longer waits test whether locality
	// pays off as the data set grows.
	inline void register_steal_data_columns(benchmark::internal::Benchmark* bench, std::vector<int64_t> args, bool include_own_subtree)
	{
		const auto add = [&](steal_arm_t arm, int64_t widen)
		{
			std::vector<int64_t> point = args;
			point.push_back(int64_t(arm));
			point.push_back(widen);
			bench->Args(point);
		};

		add(steal_arm_t::none, 0);
		add(steal_arm_t::every_subtree, 0);

		if (include_own_subtree)
			add(steal_arm_t::own_subtree, 0);

		add(steal_arm_t::own_then_every_timed, 250);

#if defined(_WIN32)
		for (int64_t widen_ns : { int64_t(250), int64_t(1000), int64_t(4000) })
			add(steal_arm_t::topology_timed, widen_ns);
#endif
	}
}
