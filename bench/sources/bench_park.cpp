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

#include "bench_graph_workload.h"
#include "bench_utils.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <type_traits>
#include <vector>

using namespace joblet;
using namespace joblet_bench;

// Benchmarks worker park and wake protocols under chain, wake-latency, and add-overhead workloads.
//
// Protocols:
//  * spin: control; idle workers never park.
//  * mutex: generation counter under a mutex; every add increments it and notifies one worker.
//  * event_count: a worker increments a waiter count, runs a seq_cst fence, retries try_remove,
//    and sleeps. Each add runs a seq_cst fence after publish and wakes a worker only if the
//    waiter count is non-zero.
//  * idle_mask: tree protocol with k_idle_wake enabled. The tree keeps a mask of subtrees with
//    no awake worker and add returns it with a plain load (publish is already a locked RMW).
//    A worker calls announce_idle, retries try_remove, and sleeps on its subtree slot. An add
//    with a non-zero mask claims the lowest set bit with claim_idle_worker and notifies that slot.
//  * idle_mask_random: same as idle_mask, but claims a random set bit instead of the lowest.
//  * idle_mask_highest: same as idle_mask, but claims the highest set bit to always wake one
//    fixed worker far from the producer. Together with idle_mask_random, this separates short
//    sleep duration from core proximity.
//
// Rows with the _aliased suffix use half as many subtrees as threads so two workers share each
// subtree.

namespace
{
	// Retry count before a worker parks. A single miss does not mean the tree is empty.
	constexpr uint32_t k_num_retries_before_parking = 32;

	// Watchdog timeout for a parked worker so a lost wake fails the benchmark instead of a hang.
	constexpr std::chrono::seconds k_park_timeout{ 30 };

	constexpr uint32_t k_park_chain_length = 2048;

	enum class wake_protocol_t : uint32_t
	{
		spin = 0,
		mutex = 1,
		event_count = 2,
		idle_mask = 3,
		idle_mask_random = 4,
		idle_mask_highest = 5,
	};

	constexpr uint32_t k_num_wake_protocols = 6;

	// All three variants use the idle-mask protocol and differ only in claim selection.
	constexpr bool is_idle_protocol(wake_protocol_t protocol)
	{
		return protocol == wake_protocol_t::idle_mask || protocol == wake_protocol_t::idle_mask_random
			|| protocol == wake_protocol_t::idle_mask_highest;
	}

	// Define both deferred-clear modes explicitly so build-time macros cannot collapse the two arms.
	struct defer_clear_settings_t : bench_settings_t
	{
		static constexpr bool k_defer_cached_leaf_clear = true;
	};

	struct no_defer_clear_settings_t : bench_settings_t
	{
		static constexpr bool k_defer_cached_leaf_clear = false;
	};

	using defer_clear_tree_t = joblet_tree_t<4, defer_clear_settings_t>;
	using no_defer_clear_tree_t = joblet_tree_t<4, no_defer_clear_settings_t>;

	// Separate tree types for k_idle_wake because it changes add's return type and adds a load.
	struct idle_settings_t : bench_settings_t
	{
		static constexpr bool k_idle_wake = true;
	};

	struct idle_defer_clear_settings_t : defer_clear_settings_t
	{
		static constexpr bool k_idle_wake = true;
	};

	struct idle_no_defer_clear_settings_t : no_defer_clear_settings_t
	{
		static constexpr bool k_idle_wake = true;
	};

	using idle_tree_t = joblet_tree_t<4, idle_settings_t>;
	using idle_defer_clear_tree_t = joblet_tree_t<4, idle_defer_clear_settings_t>;
	using idle_no_defer_clear_tree_t = joblet_tree_t<4, idle_no_defer_clear_settings_t>;

	template<class tree_type>
	constexpr bool has_idle_wake_v = !std::is_void_v<typename tree_type::add_result_t>;

	// Per-subtree sleep queue for the idle-mask protocol. Any worker on that subtree may take a wake.
	struct alignas(k_false_sharing_size) idle_slot_t
	{
		std::mutex mutex;
		std::condition_variable condition;

		// Guarded by mutex. Each claim adds one token; a worker consumes one on wake or before sleep.
		uint32_t num_tokens = 0;
	};

	// Shared slow-path park state. waiter_count_t sits on its own cache line because event_count
	// reads it on every add.
	struct alignas(k_false_sharing_size) park_state_t
	{
		std::mutex mutex;
		std::condition_variable condition;

		// Increments once per wake. mutex accesses it under mutex only. event_count reads it
		// without mutex on announce and updates it under mutex so a notify cannot slip past a wait.
		std::atomic<uint64_t> generation{ 0 };

		// Guarded by mutex. Set by the worker that ends the round so no worker sleeps afterward.
		bool is_done = false;

		// Idle-mask shutdown flag; workers check it under their own slot mutex.
		std::atomic<bool> idle_done{ false };
		uint32_t num_idle_slots = 0;

		// Fixed per benchmark row before workers start; selects idle_mask_random or idle_mask_highest.
		bool claim_random = false;
		bool claim_highest = false;
		idle_slot_t idle_slots[tree_t::k_max_subtrees];
	};

	struct alignas(k_false_sharing_size) waiter_count_t
	{
		std::atomic<uint32_t> value{ 0 };
	};

	// Per-worker counters on separate cache lines, updated once at the end of each round.
	struct alignas(k_false_sharing_size) park_counts_t
	{
		uint64_t num_ops = 0;
		uint64_t num_sleeps = 0;
		uint64_t num_wakes = 0;
	};

	void wake_all(park_state_t& park_state)
	{
		{
			std::lock_guard<std::mutex> lock(park_state.mutex);
			park_state.is_done = true;
		}

		park_state.condition.notify_all();
	}

	// Ends a round for idle-mask protocols. Locks each slot once so no worker misses idle_done.
	void wake_all_idle(park_state_t& park_state)
	{
		park_state.idle_done.store(true, std::memory_order_relaxed);

		for (uint32_t slot_index = 0; slot_index < park_state.num_idle_slots; ++slot_index)
		{
			idle_slot_t& slot = park_state.idle_slots[slot_index];

			{
				std::lock_guard<std::mutex> lock(slot.mutex);
			}

			slot.condition.notify_all();
		}
	}

	template<wake_protocol_t protocol>
	void wake_all_for(park_state_t& park_state)
	{
		if constexpr (is_idle_protocol(protocol))
			wake_all_idle(park_state);
		else
			wake_all(park_state);
	}

	// Resets per-subtree slots outside the timed window before workers start.
	void reset_idle_slots(park_state_t& park_state, uint32_t num_slots)
	{
		park_state.idle_done.store(false, std::memory_order_relaxed);
		park_state.num_idle_slots = num_slots;

		for (uint32_t slot_index = 0; slot_index < num_slots; ++slot_index)
			park_state.idle_slots[slot_index].num_tokens = 0;
	}

	// Runs the add-side wake check after publish and returns the number of wakes issued (0 or 1).
	template<wake_protocol_t protocol>
	uint32_t notify_after_add(park_state_t& park_state, waiter_count_t& waiters)
	{
		if constexpr (protocol == wake_protocol_t::mutex)
		{
			{
				std::lock_guard<std::mutex> lock(park_state.mutex);
				park_state.generation.store(park_state.generation.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
			}

			park_state.condition.notify_one();
			return 1;
		}
		else if constexpr (protocol == wake_protocol_t::event_count)
		{
			// Full fence orders the waiter load after the add publish against the worker's announce fence.
			std::atomic_thread_fence(std::memory_order_seq_cst);

			if (waiters.value.load(std::memory_order_relaxed) == 0) [[likely]]
				return 0;

			{
				std::lock_guard<std::mutex> lock(park_state.mutex);
				park_state.generation.fetch_add(1, std::memory_order_relaxed);
			}

			park_state.condition.notify_one();
			return 1;
		}
		else
		{
			(void)park_state;
			(void)waiters;
			return 0;
		}
	}

	// Returns one random set bit from a non-zero mask with thread-local state to avoid contention.
	inline uint64_t pick_random_bit(uint64_t mask)
	{
		thread_local uint32_t t_random_state = 0;

		if (t_random_state == 0)
			t_random_state = uint32_t(reinterpret_cast<uintptr_t>(&t_random_state) >> 4) | 1;

		t_random_state ^= t_random_state << 13;
		t_random_state ^= t_random_state >> 17;
		t_random_state ^= t_random_state << 5;

		uint32_t skip = t_random_state % uint32_t(std::popcount(mask));

		for (; skip != 0; --skip)
			mask &= mask - 1;

		return mask & (0 - mask);
	}

	// Claims one idle subtree from a non-zero mask and notifies one worker on that slot.
	template<class tree_type>
	uint32_t wake_idle_worker(tree_type& tree, park_state_t& park_state, joblet_idle_mask_t idle_mask)
	{
		// A single-bit preferred_mask tries that bit first and falls back to other set bits on conflict.
		uint64_t preferred_mask = tree_type::k_all_subtrees_mask;

		if (park_state.claim_random)
			preferred_mask = pick_random_bit(idle_mask);
		else if (park_state.claim_highest)
			preferred_mask = 1ULL << (63 - std::countl_zero(uint64_t(idle_mask)));

		const uint32_t subtree_index = tree.claim_idle_worker(idle_mask, preferred_mask);

		if (subtree_index == tree_type::k_no_idle_worker)
			return 0;	// Other adds already claimed every subtree in the mask.

		idle_slot_t& slot = park_state.idle_slots[subtree_index];

		{
			std::lock_guard<std::mutex> lock(slot.mutex);
			++slot.num_tokens;
		}

		slot.condition.notify_one();
		return 1;
	}

	// Adds a normal-priority joblet, runs the protocol's wake path, and returns the wake count.
	template<wake_protocol_t protocol, class tree_type>
	uint32_t add_and_notify(tree_type& tree, typename tree_type::thread_context_t& context, joblet_t& joblet,
		park_state_t& park_state, waiter_count_t& waiters)
	{
		if constexpr (is_idle_protocol(protocol))
		{
			(void)waiters;

			const joblet_idle_mask_t idle_mask = tree.add(context, joblet, uint32_t(joblet_priority_t::normal));

			if (idle_mask == 0) [[likely]]
				return 0;

			return wake_idle_worker(tree, park_state, idle_mask);
		}
		else
		{
			tree.add(context, joblet, uint32_t(joblet_priority_t::normal));
			return notify_after_add<protocol>(park_state, waiters);
		}
	}

	enum class park_result_t
	{
		woke,
		took,
		timed_out,
	};

	// Sleeps under the mutex protocol while generation matches seen_generation.
	// Any add after the last wake increments generation under mutex, so no wake is lost.
	park_result_t park_mutex(park_state_t& park_state, uint64_t& seen_generation, bench_clock_t::time_point watchdog,
		uint64_t& num_sleeps)
	{
		std::unique_lock<std::mutex> lock(park_state.mutex);

		const auto is_awake = [&park_state, &seen_generation]
		{
			return park_state.is_done || park_state.generation.load(std::memory_order_relaxed) != seen_generation;
		};

		park_result_t result = park_result_t::woke;

		if (!is_awake())
		{
			++num_sleeps;

			if (!park_state.condition.wait_until(lock, watchdog, is_awake))
				result = park_result_t::timed_out;
		}

		seen_generation = park_state.generation.load(std::memory_order_relaxed);
		return result;
	}

	// Sleeps under the event-count protocol: announce, fence, retry try_remove, then sleep if
	// generation did not change. Pairs with notify_after_add's fence so either try_remove sees
	// the add or the add sees the waiter count.
	template<class tree_type>
	park_result_t park_event_count(tree_type& tree, typename tree_type::thread_context_t& context,
		park_state_t& park_state, waiter_count_t& waiters, bench_clock_t::time_point watchdog,
		joblet_t*& out_joblet, uint64_t& num_sleeps)
	{
		waiters.value.fetch_add(1, std::memory_order_seq_cst);
		const uint64_t seen_generation = park_state.generation.load(std::memory_order_relaxed);

		// Required on AArch64: the tree walk uses ldapr, which an earlier release store does not order.
		std::atomic_thread_fence(std::memory_order_seq_cst);

		out_joblet = tree.try_remove(context);

		park_result_t result = out_joblet != nullptr ? park_result_t::took : park_result_t::woke;

		if (out_joblet == nullptr && !tree.contains())
		{
			std::unique_lock<std::mutex> lock(park_state.mutex);

			const auto is_awake = [&park_state, seen_generation]
			{
				return park_state.is_done || park_state.generation.load(std::memory_order_relaxed) != seen_generation;
			};

			if (!is_awake())
			{
				++num_sleeps;

				if (!park_state.condition.wait_until(lock, watchdog, is_awake))
					result = park_result_t::timed_out;
			}
		}

		waiters.value.fetch_sub(1, std::memory_order_relaxed);
		return result;
	}

	// Sleeps under the idle-mask protocol: announce_idle, retry try_remove, check contains()
	// read-only, then sleep until a token arrives or idle_done is set. The fence inside
	// announce_idle pairs with add's publish, and the read-only check closes clear windows.
	//
	// Always calls cancel_idle on exit because this worker is now awake on its subtree. If an add
	// already claimed the bit, its token stays in the slot for the next worker that parks.
	template<class tree_type>
	park_result_t park_idle_mask(tree_type& tree, typename tree_type::thread_context_t& context, uint32_t subtree_index,
		park_state_t& park_state, bench_clock_t::time_point watchdog, joblet_t*& out_joblet, uint64_t& num_sleeps)
	{
		tree.announce_idle(context);

		out_joblet = tree.try_remove(context);

		park_result_t result = out_joblet != nullptr ? park_result_t::took : park_result_t::woke;

		if (out_joblet == nullptr && !tree.contains())
		{
			idle_slot_t& slot = park_state.idle_slots[subtree_index];

			std::unique_lock<std::mutex> lock(slot.mutex);

			const auto is_awake = [&park_state, &slot]
			{
				return slot.num_tokens != 0 || park_state.idle_done.load(std::memory_order_relaxed);
			};

			if (!is_awake())
			{
				++num_sleeps;

				if (!slot.condition.wait_until(lock, watchdog, is_awake))
					result = park_result_t::timed_out;
			}

			if (slot.num_tokens != 0)
				--slot.num_tokens;
		}

		tree.cancel_idle(context);
		return result;
	}

	// Traverses a serial chain DAG (as in bm_task_graph_chain) and parks idle workers after retries.
	template<wake_protocol_t protocol, class tree_type>
	void run_chain_park_traversal(tree_type& tree, typename tree_type::thread_context_t& context, uint32_t subtree_index,
		dag_joblet_t* nodes, const dag_topology_t& topology, park_state_t& park_state, waiter_count_t& waiters,
		std::atomic<bool>& done, std::atomic<bool>& timed_out, latency_histogram_t& histogram,
		bench_clock_t::time_point watchdog, park_counts_t& out_counts)
	{
		uint64_t num_ops = 0;
		uint64_t num_sleeps = 0;
		uint64_t num_wakes = 0;
		uint32_t num_misses = 0;
		uint64_t seen_generation = 0;

		while (!done.load(std::memory_order_relaxed))	// Relaxed: see run_dag_traversal.
		{
			joblet_t* removed = tree.try_remove(context);

			if (removed == nullptr) [[unlikely]]
			{
				cpu_relax();

				if constexpr (protocol == wake_protocol_t::spin)
				{
					if (++num_misses >= k_watchdog_check_interval)
					{
						num_misses = 0;
						if (bench_clock_t::now() >= watchdog)
						{
							timed_out.store(true, std::memory_order_relaxed);
							done.store(true, std::memory_order_relaxed);
							break;
						}
					}
					continue;
				}
				else
				{
					if (++num_misses < k_num_retries_before_parking)
						continue;

					num_misses = 0;

					park_result_t result;

					if constexpr (protocol == wake_protocol_t::mutex)
						result = park_mutex(park_state, seen_generation, watchdog, num_sleeps);
					else if constexpr (is_idle_protocol(protocol))
						result = park_idle_mask(tree, context, subtree_index, park_state, watchdog, removed, num_sleeps);
					else
						result = park_event_count(tree, context, park_state, waiters, watchdog, removed, num_sleeps);

					if (result == park_result_t::timed_out)
					{
						timed_out.store(true, std::memory_order_relaxed);
						done.store(true, std::memory_order_relaxed);
						wake_all_for<protocol>(park_state);
						break;
					}

					if (result != park_result_t::took)
						continue;
				}
			}

			num_misses = 0;
			dag_joblet_t& node = *to_bench_joblet<dag_joblet_t>(removed);
			const uint32_t index = uint32_t(&node - nodes);

			node.dispatch();

			const int64_t dispatched_ns = now_ns();
			histogram.add(double(dispatched_ns - node.issued_ns));

			++num_ops;

			if (index == topology.sink_index) [[unlikely]]
			{
				done.store(true, std::memory_order_relaxed);

				if constexpr (protocol != wake_protocol_t::spin)
					wake_all_for<protocol>(park_state);

				break;
			}

			dag_joblet_t& successor = nodes[topology.dependent_indices[node.first_dependent]];

			successor.issued_ns = now_ns();
			num_wakes += add_and_notify<protocol>(tree, context, successor, park_state, waiters);
		}

		out_counts.num_ops += num_ops;
		out_counts.num_sleeps += num_sleeps;
		out_counts.num_wakes += num_wakes;
	}

	template<class tree_type>
	void run_chain_park_row(benchmark::State& state, bool is_aliased)
	{
		const uint32_t num_threads = uint32_t(state.range(0));
		const wake_protocol_t protocol = wake_protocol_t(uint32_t(state.range(1)));

		const dag_topology_t topology = build_chain_topology(k_park_chain_length);

		// Assign two workers per subtree when aliased; worker i binds to subtree i modulo num_subtrees.
		const uint32_t num_subtrees = is_aliased ? (std::max)(num_threads / 2, 1U) : num_threads;
		tree_type tree(num_subtrees);

		basic_worker_team_t<tree_type> team(num_threads, &tree);
		bench_accumulator_t accumulator;

		std::unique_ptr<dag_joblet_t[]> nodes(new dag_joblet_t[topology.num_nodes]);

		for (uint32_t index = 0; index < topology.num_nodes; ++index)
		{
			nodes[index].first_dependent = topology.first_dependent[index];
			nodes[index].num_dependents = topology.num_dependents[index];
		}

		park_state_t park_state;
		waiter_count_t waiters;
		park_state.claim_random = protocol == wake_protocol_t::idle_mask_random;
		park_state.claim_highest = protocol == wake_protocol_t::idle_mask_highest;

		std::atomic<bool> done{ false };
		std::atomic<bool> timed_out{ false };

		std::vector<latency_histogram_t> histograms(num_threads);
		std::vector<park_counts_t> counts(num_threads);
		uint64_t previous_total_ops = 0;

		for (auto _ : state)
		{
			done.store(false, std::memory_order_relaxed);
			timed_out.store(false, std::memory_order_relaxed);

			// Untimed reset before the team barrier releases workers, which orders these writes before reads.
			park_state.generation.store(0, std::memory_order_relaxed);
			park_state.is_done = false;
			waiters.value.store(0, std::memory_order_relaxed);
			reset_idle_slots(park_state, num_subtrees);

			const double seconds = team.run([&](uint32_t thread_index)
				{
					auto& context = team.context(thread_index);

					const bench_clock_t::time_point watchdog = team.deadline() + k_park_timeout;

					if constexpr (has_idle_wake_v<tree_type>)
					{
						if (thread_index == 0)
						{
							nodes[0].issued_ns = now_ns();
							counts[0].num_wakes += add_and_notify<wake_protocol_t::idle_mask>(tree, context, nodes[0], park_state, waiters);
						}

						run_chain_park_traversal<wake_protocol_t::idle_mask>(tree, context, thread_index % num_subtrees, nodes.get(), topology,
							park_state, waiters, done, timed_out, histograms[thread_index], watchdog, counts[thread_index]);
					}
					else
					{
						if (thread_index == 0)
						{
							nodes[0].issued_ns = now_ns();

							switch (protocol)
							{
							case wake_protocol_t::mutex:
								counts[0].num_wakes += add_and_notify<wake_protocol_t::mutex>(tree, context, nodes[0], park_state, waiters);
								break;
							case wake_protocol_t::event_count:
								counts[0].num_wakes += add_and_notify<wake_protocol_t::event_count>(tree, context, nodes[0], park_state, waiters);
								break;
							default:
								counts[0].num_wakes += add_and_notify<wake_protocol_t::spin>(tree, context, nodes[0], park_state, waiters);
								break;
							}
						}

						switch (protocol)
						{
						case wake_protocol_t::mutex:
							run_chain_park_traversal<wake_protocol_t::mutex>(tree, context, thread_index % num_subtrees, nodes.get(), topology,
								park_state, waiters, done, timed_out, histograms[thread_index], watchdog, counts[thread_index]);
							break;
						case wake_protocol_t::event_count:
							run_chain_park_traversal<wake_protocol_t::event_count>(tree, context, thread_index % num_subtrees, nodes.get(), topology,
								park_state, waiters, done, timed_out, histograms[thread_index], watchdog, counts[thread_index]);
							break;
						default:
							run_chain_park_traversal<wake_protocol_t::spin>(tree, context, thread_index % num_subtrees, nodes.get(), topology,
								park_state, waiters, done, timed_out, histograms[thread_index], watchdog, counts[thread_index]);
							break;
						}
					}
				});

			uint64_t total_ops = 0;
			for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
				total_ops += counts[thread_index].num_ops;

			if (timed_out.load(std::memory_order_relaxed))
			{
				state.SkipWithError("The chain did not finish before the watchdog, a wake up was lost");
				break;
			}

			if (total_ops - previous_total_ops != topology.num_nodes)
			{
				state.SkipWithError("The chain did not visit every node");
				break;
			}

			state.SetIterationTime(seconds);
			accumulator.add(seconds, topology.num_nodes);
			previous_total_ops = total_ops;
		}

		latency_histogram_t merged;
		uint64_t total_ops = 0;
		uint64_t total_sleeps = 0;
		uint64_t total_wakes = 0;

		for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
		{
			merged.merge(histograms[thread_index]);
			total_ops += counts[thread_index].num_ops;
			total_sleeps += counts[thread_index].num_sleeps;
			total_wakes += counts[thread_index].num_wakes;
		}

		merged.report(state);

		// Normalize sleeps and wakes per node so they compare directly against time per node.
		state.counters["sleeps_per_node"] = total_ops != 0 ? double(total_sleeps) / double(total_ops) : 0.0;
		state.counters["wakes_per_node"] = total_ops != 0 ? double(total_wakes) / double(total_ops) : 0.0;

		check_fast_path(state, team);
		drain_tree(state, team);
		report_barrier_parks(state, team);

		accumulator.report(state);
	}
}

// Measures a serial chain DAG with workers that park when idle.
//
// Compares defer:1 against defer:0 across all wake protocols to test whether idle worker parks
// close the deferred-clear gap on bm_task_graph_chain. Also compares wake protocols on
// add-to-dispatch latency and per-node cost. protocol:0 (spin) is the control.
static void run_chain_park(benchmark::State& state, bool is_aliased)
{
	const bool is_idle_mask = is_idle_protocol(wake_protocol_t(uint32_t(state.range(1))));

	if (state.range(2) != 0)
	{
		if (is_idle_mask)
			run_chain_park_row<idle_defer_clear_tree_t>(state, is_aliased);
		else
			run_chain_park_row<defer_clear_tree_t>(state, is_aliased);
	}
	else
	{
		if (is_idle_mask)
			run_chain_park_row<idle_no_defer_clear_tree_t>(state, is_aliased);
		else
			run_chain_park_row<no_defer_clear_tree_t>(state, is_aliased);
	}
}

static void bm_task_graph_chain_park(benchmark::State& state)
{
	run_chain_park(state, false);
}

// Runs the same chain workload with two workers per subtree.
static void bm_task_graph_chain_park_aliased(benchmark::State& state)
{
	run_chain_park(state, true);
}

static void register_chain_park_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	// Sweep thread counts, wake protocols, and deferred-clear modes.
	for (int64_t defer : { 1, 0 })
	{
		for (int64_t protocol = 0; protocol < int64_t(k_num_wake_protocols); ++protocol)
		{
			for (int64_t num_threads : { int64_t(1), int64_t(2), int64_t(4), max_threads })
			{
				if (num_threads <= max_threads)
					bench->Args({ num_threads, protocol, defer });
			}
		}
	}

	bench->ArgNames({ "threads", "protocol", "defer" });
	bench->UseManualTime();
}

BENCHMARK(bm_task_graph_chain_park)->Apply(register_chain_park_sweep);

static void register_chain_park_aliased_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	// Start at two threads because one thread cannot alias a subtree.
	for (int64_t defer : { 1, 0 })
	{
		for (int64_t protocol = 0; protocol < int64_t(k_num_wake_protocols); ++protocol)
		{
			for (int64_t num_threads : { int64_t(2), int64_t(4), max_threads })
			{
				if (num_threads <= max_threads)
					bench->Args({ num_threads, protocol, defer });
			}
		}
	}

	bench->ArgNames({ "threads", "protocol", "defer" });
	bench->UseManualTime();
}

BENCHMARK(bm_task_graph_chain_park_aliased)->Apply(register_chain_park_aliased_sweep);

//////////////////////////////////////////////////////////////////////////

namespace
{
	// Delay between probes so all workers exhaust their retries and sleep before the next add.
	constexpr std::chrono::microseconds k_wake_probe_gap{ 50 };
	constexpr uint32_t k_num_wake_probes = 128;

	// Use 64 ns histogram buckets (1 ms range) because a wake can exceed the 16 us 1 ns-bucket
	// range and the clock ticks at 41.67 ns.
	constexpr double k_wake_bucket_ns = 64.0;

	// Isolated on its own cache line so worker writes to dispatched do not contend with other data.
	struct alignas(k_false_sharing_size) wake_probe_t : joblet_t
	{
		int64_t issued_ns = 0;
		std::atomic<bool> dispatched{ false };
	};

	template<wake_protocol_t protocol, class tree_type>
	void run_wake_probe_producer(typename tree_type::thread_context_t& context, tree_type& tree, wake_probe_t& probe,
		park_state_t& park_state, waiter_count_t& waiters, std::atomic<bool>& done, std::atomic<bool>& timed_out,
		bench_clock_t::time_point watchdog, park_counts_t& out_counts)
	{
		uint64_t num_wakes = 0;

		for (uint32_t probe_index = 0; probe_index < k_num_wake_probes; ++probe_index)
		{
			// Busy-wait between probes so the measurement excludes the producer's own wake time.
			const bench_clock_t::time_point next = bench_clock_t::now() + k_wake_probe_gap;
			while (bench_clock_t::now() < next)
				cpu_relax();

			// Relaxed: the add below publishes with release, and the worker's try_remove acquires it.
			probe.dispatched.store(false, std::memory_order_relaxed);
			probe.issued_ns = now_ns();

			num_wakes += add_and_notify<protocol>(tree, context, probe, park_state, waiters);

			uint32_t num_polls = 0;
			while (!probe.dispatched.load(std::memory_order_acquire))
			{
				cpu_relax();

				if (++num_polls >= k_watchdog_check_interval)
				{
					num_polls = 0;
					if (bench_clock_t::now() >= watchdog)
					{
						timed_out.store(true, std::memory_order_relaxed);
						break;
					}
				}
			}

			if (timed_out.load(std::memory_order_relaxed))
				break;
		}

		done.store(true, std::memory_order_relaxed);

		if constexpr (protocol != wake_protocol_t::spin)
			wake_all_for<protocol>(park_state);

		out_counts.num_wakes += num_wakes;
	}

	template<wake_protocol_t protocol, class tree_type>
	void run_wake_probe_worker(typename tree_type::thread_context_t& context, uint32_t subtree_index, tree_type& tree, park_state_t& park_state,
		waiter_count_t& waiters, std::atomic<bool>& done, std::atomic<bool>& timed_out, latency_histogram_t& histogram,
		bench_clock_t::time_point watchdog, park_counts_t& out_counts)
	{
		uint64_t num_ops = 0;
		uint64_t num_sleeps = 0;
		uint32_t num_misses = 0;
		uint64_t seen_generation = 0;

		while (!done.load(std::memory_order_relaxed))
		{
			joblet_t* removed = tree.try_remove(context);

			if (removed == nullptr)
			{
				cpu_relax();

				if constexpr (protocol != wake_protocol_t::spin)
				{
					if (++num_misses < k_num_retries_before_parking)
						continue;

					num_misses = 0;

					park_result_t result;

					if constexpr (protocol == wake_protocol_t::mutex)
						result = park_mutex(park_state, seen_generation, watchdog, num_sleeps);
					else if constexpr (is_idle_protocol(protocol))
						result = park_idle_mask(tree, context, subtree_index, park_state, watchdog, removed, num_sleeps);
					else
						result = park_event_count(tree, context, park_state, waiters, watchdog, removed, num_sleeps);

					if (result == park_result_t::timed_out)
					{
						timed_out.store(true, std::memory_order_relaxed);
						break;
					}

					if (result != park_result_t::took)
						continue;
				}
				else
				{
					continue;
				}
			}

			num_misses = 0;

			wake_probe_t& probe = *to_bench_joblet<wake_probe_t>(removed);
			histogram.add(double(now_ns() - probe.issued_ns) / k_wake_bucket_ns);
			++num_ops;

			probe.dispatched.store(true, std::memory_order_release);
		}

		out_counts.num_ops += num_ops;
		out_counts.num_sleeps += num_sleeps;
	}
}

// Measures add-to-dispatch latency when all workers are asleep.
//
// Thread 0 acts as a dedicated producer: it waits k_wake_probe_gap, adds one probe into its
// own subtree, and waits for dispatch. Other threads steal the probe. protocol:0 (spin) is
// the steal-only control; the gap from spin to each park protocol is the wake latency.
template<class tree_type>
static void run_wake_latency_row(benchmark::State& state, bool is_aliased)
{
	const uint32_t num_threads = uint32_t(state.range(0));
	const wake_protocol_t protocol = wake_protocol_t(uint32_t(state.range(1)));

	// Assign two threads per subtree when aliased (see run_chain_park_row).
	const uint32_t num_subtrees = is_aliased ? (std::max)(num_threads / 2, 1U) : num_threads;
	tree_type tree(num_subtrees);

	basic_worker_team_t<tree_type> team(num_threads, &tree);

	wake_probe_t probe;
	park_state_t park_state;
	waiter_count_t waiters;
	park_state.claim_random = protocol == wake_protocol_t::idle_mask_random;
	park_state.claim_highest = protocol == wake_protocol_t::idle_mask_highest;

	std::atomic<bool> done{ false };
	std::atomic<bool> timed_out{ false };

	std::vector<latency_histogram_t> histograms(num_threads);
	std::vector<park_counts_t> counts(num_threads);

	for (auto _ : state)
	{
		done.store(false, std::memory_order_relaxed);
		timed_out.store(false, std::memory_order_relaxed);

		park_state.generation.store(0, std::memory_order_relaxed);
		park_state.is_done = false;
		waiters.value.store(0, std::memory_order_relaxed);
		reset_idle_slots(park_state, num_subtrees);

		const double seconds = team.run([&](uint32_t thread_index)
			{
				auto& context = team.context(thread_index);

				const bench_clock_t::time_point watchdog = team.deadline() + k_park_timeout;

				if constexpr (has_idle_wake_v<tree_type>)
				{
					if (thread_index == 0)
						run_wake_probe_producer<wake_protocol_t::idle_mask>(context, tree, probe, park_state, waiters,
							done, timed_out, watchdog, counts[0]);
					else
						run_wake_probe_worker<wake_protocol_t::idle_mask>(context, thread_index % num_subtrees, tree, park_state, waiters, done,
							timed_out, histograms[thread_index], watchdog, counts[thread_index]);

					return;
				}
				else
				{
					if (thread_index == 0)
					{
						switch (protocol)
						{
						case wake_protocol_t::mutex:
							run_wake_probe_producer<wake_protocol_t::mutex>(context, tree, probe, park_state, waiters,
								done, timed_out, watchdog, counts[0]);
							break;
						case wake_protocol_t::event_count:
							run_wake_probe_producer<wake_protocol_t::event_count>(context, tree, probe, park_state, waiters,
								done, timed_out, watchdog, counts[0]);
							break;
						default:
							run_wake_probe_producer<wake_protocol_t::spin>(context, tree, probe, park_state, waiters,
								done, timed_out, watchdog, counts[0]);
							break;
						}

						return;
					}

					switch (protocol)
					{
					case wake_protocol_t::mutex:
						run_wake_probe_worker<wake_protocol_t::mutex>(context, thread_index % num_subtrees, tree, park_state, waiters, done, timed_out,
							histograms[thread_index], watchdog, counts[thread_index]);
						break;
					case wake_protocol_t::event_count:
						run_wake_probe_worker<wake_protocol_t::event_count>(context, thread_index % num_subtrees, tree, park_state, waiters, done,
							timed_out, histograms[thread_index], watchdog, counts[thread_index]);
						break;
					default:
						run_wake_probe_worker<wake_protocol_t::spin>(context, thread_index % num_subtrees, tree, park_state, waiters, done, timed_out,
							histograms[thread_index], watchdog, counts[thread_index]);
						break;
					}
				}
			});

		if (timed_out.load(std::memory_order_relaxed))
		{
			state.SkipWithError("A probe was not dispatched before the watchdog, a wake up was lost");
			break;
		}

		state.SetIterationTime(seconds);
	}

	latency_histogram_t merged;
	uint64_t total_ops = 0;
	uint64_t total_sleeps = 0;
	uint64_t total_wakes = 0;

	for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
	{
		merged.merge(histograms[thread_index]);
		total_ops += counts[thread_index].num_ops;
		total_sleeps += counts[thread_index].num_sleeps;
		total_wakes += counts[thread_index].num_wakes;
	}

	state.counters["p50_ns"] = merged.percentile(0.50) * k_wake_bucket_ns;
	state.counters["p99_ns"] = merged.percentile(0.99) * k_wake_bucket_ns;
	state.counters["max_ns"] = merged.max_ns() * k_wake_bucket_ns;
	state.counters["samples"] = double(merged.count());

	// Normalize per probe; sleeps_per_node near the worker count confirms workers slept between probes.
	state.counters["sleeps_per_node"] = total_ops != 0 ? double(total_sleeps) / double(total_ops) : 0.0;
	state.counters["wakes_per_node"] = total_ops != 0 ? double(total_wakes) / double(total_ops) : 0.0;

	check_fast_path(state, team);
	drain_tree(state, team);
}

static void run_wake_latency(benchmark::State& state, bool is_aliased)
{
	if (is_idle_protocol(wake_protocol_t(uint32_t(state.range(1)))))
		run_wake_latency_row<idle_tree_t>(state, is_aliased);
	else
		run_wake_latency_row<tree_t>(state, is_aliased);
}

static void bm_wake_latency(benchmark::State& state)
{
	run_wake_latency(state, false);
}

// Runs the same wake-latency probe with two threads per subtree.
static void bm_wake_latency_aliased(benchmark::State& state)
{
	run_wake_latency(state, true);
}

static void register_wake_latency_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	for (int64_t protocol = 0; protocol < int64_t(k_num_wake_protocols); ++protocol)
	{
		for (int64_t num_threads : { int64_t(2), int64_t(4), max_threads })
		{
			if (num_threads <= max_threads)
				bench->Args({ num_threads, protocol });
		}
	}

	bench->ArgNames({ "threads", "protocol" });
	bench->UseManualTime();
}

BENCHMARK(bm_wake_latency)->Apply(register_wake_latency_sweep);
BENCHMARK(bm_wake_latency_aliased)->Apply(register_wake_latency_sweep);

//////////////////////////////////////////////////////////////////////////

// Measures the add-side cost of each wake protocol when no worker waits.
//
// Runs bm_add at normal priority with each protocol's post-add check: spin (control),
// mutex (locks and notifies every add), event_count (fence and zero load), and idle_mask
// (plain load of a zero mask).
template<class tree_type>
static void run_add_wake_check(benchmark::State& state)
{
	const wake_protocol_t protocol = wake_protocol_t(uint32_t(state.range(0)));

	tree_type tree(1);

	basic_worker_team_t<tree_type> team(1, &tree);
	joblet_pool_t<compact_joblet_t> pool(1, k_batch_size);
	bench_accumulator_t accumulator;

	park_state_t park_state;
	waiter_count_t waiters;
	park_state.claim_random = protocol == wake_protocol_t::idle_mask_random;
	park_state.claim_highest = protocol == wake_protocol_t::idle_mask_highest;

	for (auto _ : state)
	{
		double seconds = 0.0;

		team.run([&](uint32_t thread_index)
			{
				auto& context = team.context(thread_index);

				compact_joblet_t* joblets = pool.thread_slice(thread_index);

				const auto add_all = [&]<wake_protocol_t add_protocol>()
				{
					const bench_clock_t::time_point start = bench_clock_t::now();

					for (uint32_t index = 0; index < k_batch_size; ++index)
						add_and_notify<add_protocol>(tree, context, joblets[index], park_state, waiters);

					const bench_clock_t::time_point end = bench_clock_t::now();
					seconds = elapsed_seconds(start, end);
				};

				if constexpr (has_idle_wake_v<tree_type>)
				{
					(void)protocol;
					add_all.template operator()<wake_protocol_t::idle_mask>();
				}
				else
				{
					switch (protocol)
					{
					case wake_protocol_t::mutex:
						add_all.template operator()<wake_protocol_t::mutex>();
						break;
					case wake_protocol_t::event_count:
						add_all.template operator()<wake_protocol_t::event_count>();
						break;
					default:
						add_all.template operator()<wake_protocol_t::spin>();
						break;
					}
				}
			});

		state.SetIterationTime(seconds);
		accumulator.add(seconds, k_batch_size);

		check_fast_path(state, team);
		drain_tree(state, team);
	}

	accumulator.report(state);
}

static void bm_add_wake_check(benchmark::State& state)
{
	if (is_idle_protocol(wake_protocol_t(uint32_t(state.range(0)))))
		run_add_wake_check<idle_tree_t>(state);
	else
		run_add_wake_check<tree_t>(state);
}

BENCHMARK(bm_add_wake_check)
	->UseManualTime()
	->ArgName("protocol")
	->DenseRange(0, int64_t(k_num_wake_protocols) - 1);
