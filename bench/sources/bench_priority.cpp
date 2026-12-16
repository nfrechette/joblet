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

#include "bench_steal_policy.h"
#include "bench_utils.h"

#include <algorithm>
#include <chrono>
#include <initializer_list>
#include <vector>

using namespace joblet;
using namespace joblet_bench;

// Baseline resident joblets per thread (one leaf) to match bm_scaling_local.
// Spreads four priorities across one leaf where their work masks share one cache line.
static constexpr uint32_t k_working_set_per_thread = 64;

// Larger occupancy point (25% of a subtree) to test whether mixed workloads lose throughput
// because 64 joblets per thread leaves too few high-priority joblets local to each subtree.
static constexpr uint32_t k_matched_working_set_per_thread = 1024;

// Background low-priority joblets per loader in the latency benchmarks.
static constexpr uint32_t k_load_per_thread = 64;

//////////////////////////////////////////////////////////////////////////

namespace
{
	// bench_utils.h defines the priority mix table, draw helper, probe_joblet_t, and
	// k_mixed_starvation_attempts so the oneTBB comparison arms share the same workload.

	// Runs the steady-state loop with a fresh priority draw per operation.
	// Returns the completed pair count (or k_starved) and records the longest retry streak.
	template<class tree_type>
	uint64_t run_mixed_window(typename tree_type::thread_context_t& context, const basic_worker_team_t<tree_type>& team,
		const priority_mix_t& mix, uint32_t& random_state, uint32_t& out_max_retries)
	{
		tree_type& tree = *team.tree();

		const bench_clock_t::time_point deadline = team.deadline();
		uint64_t num_ops = 0;

		// Accumulate locally and store once after the window to avoid cache-line contention across threads.
		uint32_t max_retries = 0;

		do
		{
			for (uint32_t op_index = 0; op_index < k_ops_per_deadline_check; ++op_index)
			{
				joblet_t* joblet = nullptr;
				uint32_t attempt = 0;

				for (; joblet == nullptr; ++attempt)
				{
					if (attempt >= k_mixed_starvation_attempts) [[unlikely]]
						return k_starved;

					joblet = tree.try_remove(context);
				}

				max_retries = std::max(max_retries, attempt - 1);

				to_bench_joblet<bench_joblet_t>(joblet)->dispatch();

				// Draw a fresh priority on each add rather than reuse the removed priority.
				// Reused priorities pin every joblet, so only the highest priority circulates while lower
				// priorities sit idle. A fresh draw keeps all four priorities active.
				tree.add(context, *joblet, uint32_t(draw_priority(mix, random_state)));
				++num_ops;
			}
		} while (bench_clock_t::now() < deadline);

		out_max_retries = std::max(out_max_retries, max_retries);

		return num_ops;
	}
}

//////////////////////////////////////////////////////////////////////////

// Measures steady-state throughput with multiple priorities live at once.
//
// Compare each mix against mix 0 (all normal) as the control. Multiple live priorities affect
// throughput in two ways: higher priorities exit the priority loop earlier, while writes to
// four priority masks contend on the same leaf cache line.
//
// Resident priority percentages measure starvation: strict priority drains high work first,
// so the resident population drifts toward lower priorities. Collected via get_stats between
// windows at zero timed cost. layout is non-null for bm_domain_mix only.
template<class tree_type>
static void run_priority_mix(benchmark::State& state, const domain_layout_t* layout)
{
	const uint32_t num_threads = uint32_t(state.range(0));
	const uint32_t mix_index = uint32_t(state.range(1));
	const uint32_t working_set = uint32_t(state.range(2));
	const priority_mix_t& mix = k_priority_mixes[mix_index];

	tree_type tree = make_bench_tree<tree_type>(num_threads, layout);

	basic_worker_team_t<tree_type> team(num_threads, &tree);
	joblet_pool_t<bench_joblet_t> pool(num_threads, working_set);
	bench_accumulator_t accumulator;
	apply_domain_layout(team, tree, layout);

	// Seed each thread's generator once and carry its state across all timed windows.
	std::vector<padded_random_state_t> random_states(num_threads);
	for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
		random_states[thread_index].value = 0x9e3779b9u + (thread_index * 0x85ebca6bu);

	// Untimed seed from the mix table so the population starts at the target distribution.
	team.run([&](uint32_t thread_index)
		{
			auto& context = team.context(thread_index);

			bench_joblet_t* joblets = pool.thread_slice(thread_index);
			uint32_t& random_state = random_states[thread_index].value;

			for (uint32_t index = 0; index < working_set; ++index)
				tree.add(context, joblets[index], uint32_t(draw_priority(mix, random_state)));
		});

	check_fast_path(state, team);

	std::atomic<bool> starved{false};
	std::vector<uint64_t> ops_by_thread(num_threads, 0);
	std::vector<uint32_t> max_retries_by_thread(num_threads, 0);
	uint64_t previous_total_ops = 0;

	for (auto _ : state)
	{
		const double seconds = team.run([&](uint32_t thread_index)
			{
				auto& context = team.context(thread_index);

				const uint64_t num_ops = run_mixed_window(context, team, mix, random_states[thread_index].value,
					max_retries_by_thread[thread_index]);

				if (num_ops == k_starved) [[unlikely]]
					starved.store(true, std::memory_order_relaxed);
				else
					ops_by_thread[thread_index] += num_ops;
			});

		uint64_t total_ops = 0;
		for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
			total_ops += ops_by_thread[thread_index];

		state.SetIterationTime(seconds);
		accumulator.add(seconds, total_ops - previous_total_ops);
		previous_total_ops = total_ops;
	}

	if (starved.load(std::memory_order_relaxed))
		state.SkipWithError("A thread starved, even against the raised budget these rows carry");

	// Longest streak of failed try_remove calls on any thread; sizes a caller's retry loop.
	uint32_t max_retries = 0;
	for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
		max_retries = std::max(max_retries, max_retries_by_thread[thread_index]);

	state.counters["max_retries"] = double(max_retries);

	// Snapshot the settled priority distribution after all windows close (via last_round_stats).
	const auto stats = team.last_round_stats();
	const double num_resident = double(std::max(stats.num_total_joblets, 1u));

	state.counters["resident_realtime_pct"] = 100.0 * double(stats.num_joblets[uint32_t(joblet_priority_t::realtime)]) / num_resident;
	state.counters["resident_high_pct"] = 100.0 * double(stats.num_joblets[uint32_t(joblet_priority_t::high)]) / num_resident;
	state.counters["resident_normal_pct"] = 100.0 * double(stats.num_joblets[uint32_t(joblet_priority_t::normal)]) / num_resident;
	state.counters["resident_low_pct"] = 100.0 * double(stats.num_joblets[uint32_t(joblet_priority_t::low)]) / num_resident;

	// Every thread runs for the same duration, so thread_cv measures throughput spread across threads.
	state.counters["thread_cv"] = coefficient_of_variation(ops_by_thread.data(), num_threads);

	check_fast_path(state, team);
	drain_tree(state, team);

	report_barrier_parks(state, team);
	accumulator.report(state);
}

template<class tree_type>
static void bm_priority_mix_body(benchmark::State& state)
{
	run_priority_mix<tree_type>(state, nullptr);
}

static void bm_priority_mix(benchmark::State& state)
{
	bm_priority_mix_body<tree_t>(state);
}

static void register_mix_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	// Run at weight 0 only so payload work does not dilute priority selection effects.
	for (int64_t mix_index = 0; mix_index < int64_t(k_num_priority_mixes); ++mix_index)
	{
		for (int64_t num_threads = 1; num_threads <= max_threads; ++num_threads)
			bench->Args({ num_threads, mix_index, k_working_set_per_thread });
	}

	// Run the 1024-joblet occupancy control on mix 1 only to test whether local scarcity drives slowdown.
	for (int64_t num_threads = 1; num_threads <= max_threads; ++num_threads)
		bench->Args({ num_threads, 1, k_matched_working_set_per_thread });

	bench->ArgNames({ "threads", "mix", "joblets" });
	bench->UseManualTime();
}

BENCHMARK(bm_priority_mix)->Apply(register_mix_sweep);

// Compares k_topology arms on one thread so all arms share the same single-subtree count
// (see docs/benchmarks/topology.md).
static void register_topology_mix_sweep(benchmark::internal::Benchmark* bench)
{
	for (int64_t mix_index = 0; mix_index < int64_t(k_num_priority_mixes); ++mix_index)
		bench->Args({ 1, mix_index, k_working_set_per_thread });

	bench->ArgNames({ "threads", "mix", "joblets" });
	bench->UseManualTime();
}

BENCHMARK(bm_priority_mix_body<single_tree_t>)
	->Name("bm_topology_mix/topology:single_subtree")
	->Apply(register_topology_mix_sweep);

BENCHMARK(bm_priority_mix_body<tree_t>)
	->Name("bm_topology_mix/topology:single_domain")
	->Apply(register_topology_mix_sweep);

BENCHMARK(bm_priority_mix_body<multi_tree_t>)
	->Name("bm_topology_mix/topology:multi_domain")
	->Apply(register_topology_mix_sweep);

// Runs bm_priority_mix across the four domain topology arms from bm_domain_graph.
// Mixed priorities generate heavy root traffic, where domain hierarchy saves the most work
// (see docs/benchmarks/priorities.md and docs/benchmarks/topology.md).
template<class tree_type, domain_layout_kind_t layout_kind>
static void bm_domain_mix(benchmark::State& state)
{
	const uint32_t num_threads = uint32_t(state.range(0));
	const domain_layout_t layout = make_domain_layout(num_threads, layout_kind);
	const bool is_multi = joblet::joblet_impl::k_is_multi_domain<typename tree_type::settings_type>;
	const bool binds_layout = is_multi || layout_kind == domain_layout_kind_t::ccx;

	run_priority_mix<tree_type>(state, binds_layout ? &layout : nullptr);
}

static void register_domain_mix_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	for (int64_t mix_index = 0; mix_index < int64_t(k_num_priority_mixes); ++mix_index)
	{
		for (int64_t num_threads : { max_threads / 2, max_threads })
		{
			if (num_threads >= 2)
				bench->Args({ num_threads, mix_index, k_working_set_per_thread });
		}
	}

	bench->ArgNames({ "threads", "mix", "joblets" });
	bench->UseManualTime();
}

BENCHMARK(bm_domain_mix<tree_t, domain_layout_kind_t::one_domain>)
	->Name("bm_domain_mix/topology:single_domain")
	->Apply(register_domain_mix_sweep);

BENCHMARK(bm_domain_mix<multi_tree_t, domain_layout_kind_t::one_domain>)
	->Name("bm_domain_mix/topology:multi_one_domain")
	->Apply(register_domain_mix_sweep);

BENCHMARK(bm_domain_mix<multi_tree_t, domain_layout_kind_t::ccx>)
	->Name("bm_domain_mix/topology:multi_ccx")
	->Apply(register_domain_mix_sweep);

BENCHMARK(bm_domain_mix<tree_t, domain_layout_kind_t::ccx>)
	->Name("bm_domain_mix/topology:single_domain_grouped")
	->Apply(register_domain_mix_sweep);

//////////////////////////////////////////////////////////////////////////

namespace
{
	// Background loader loop that saturates the tree with low-priority work while the probe runs.
	uint64_t run_load_window(thread_context_t& context, const worker_team_t& team, const probe_joblet_t& probe)
	{
		tree_t& tree = *team.tree();

		const bench_clock_t::time_point deadline = team.deadline();
		uint64_t num_ops = 0;

		do
		{
			for (uint32_t op_index = 0; op_index < k_ops_per_deadline_check; ++op_index)
			{
				joblet_t* joblet = tree.try_remove(context);

				// Do not retry misses here; the background loop owes no throughput and ends at the deadline.
				if (joblet == nullptr) [[unlikely]]
					continue;

				to_bench_joblet<bench_joblet_t>(joblet)->dispatch();

				// Do not re-add the probe; the prober owns it and submits the next probe after dispatch.
				if (joblet != static_cast<const joblet_t*>(&probe)) [[likely]]
					tree.add(context, *joblet, uint32_t(joblet_priority_t::low));

				++num_ops;
			}
		} while (bench_clock_t::now() < deadline);

		return num_ops;
	}

	// Spins until a worker stamps the probe and returns the timestamp, or 0 after the deadline.
	int64_t wait_for_dispatch(const probe_joblet_t& probe, bench_clock_t::time_point deadline)
	{
		for (uint32_t spin_count = 0; ; ++spin_count)
		{
			const int64_t dispatched_ns = probe.dispatched_ns.load(std::memory_order_acquire);

			if (dispatched_ns != 0)
				return dispatched_ns;

			if ((spin_count & k_probe_clock_mask) == k_probe_clock_mask && bench_clock_t::now() > deadline)
				return 0;
		}
	}

	// Submits probes one at a time until the guard window, records add-to-dispatch latency, and
	// returns false if a probe times out.
	bool run_probe_window(thread_context_t& context, const worker_team_t& team, probe_joblet_t& probe,
		joblet_priority_t priority, latency_histogram_t& histogram)
	{
		tree_t& tree = *team.tree();

		const bench_clock_t::time_point deadline = team.deadline();
		const bench_clock_t::time_point stop_issuing = deadline - k_probe_guard;

		while (bench_clock_t::now() < stop_issuing)
		{
			probe.dispatched_ns.store(0, std::memory_order_relaxed);

			// Stamp before add so the latency includes the submission itself.
			const int64_t issued_ns = now_ns();

			tree.add(context, probe, uint32_t(priority));

			const int64_t dispatched_ns = wait_for_dispatch(probe, deadline);

			// Stop on timeout because the probe remains in the tree until the final drain.
			if (dispatched_ns == 0) [[unlikely]]
				return false;

			histogram.add(double(dispatched_ns - issued_ns));
		}

		return true;
	}
}

//////////////////////////////////////////////////////////////////////////

// Measures add-to-dispatch latency for urgent work while the pool is saturated with low work.
//
// Thread 0 submits a single probe into its own undrained subtree while all other threads run
// low-priority background work in their own subtrees. A loader finds the probe only when the
// root cross-check in try_remove_from_subtree sees higher-priority work and triggers a steal.
//
// The low-priority row is the control and times out by design: loaders never leave non-empty
// local subtrees for equal-priority remote work. Sweeps from 1 loader (uncontended floor) to
// all other performance cores (loaded pool). Clock reads and the timestamp store add a small
// constant overhead shared equally across all rows.
static void bm_priority_latency(benchmark::State& state)
{
	const uint32_t num_loaders = uint32_t(state.range(0));
	const joblet_priority_t probe_priority = joblet_priority_t(state.range(1));

	// Assign one subtree per thread so the prober's probe lands in a subtree no loader drains locally.
	static constexpr uint32_t k_prober_thread = 0;
	const uint32_t num_threads = num_loaders + 1;

	tree_t tree(num_threads);

	worker_team_t team(num_threads, &tree);
	joblet_pool_t<bench_joblet_t> pool(num_threads, k_load_per_thread);

	// Allocate the 64 KB histogram on the heap to keep it off the main thread stack.
	std::vector<latency_histogram_t> histograms(1);
	probe_joblet_t probe;

	std::vector<uint64_t> load_ops_by_thread(num_threads, 0);
	std::atomic<bool> picked_up{ true };

	// Untimed seed: each loader fills its own subtree with low work; the prober seeds nothing.
	team.run([&](uint32_t thread_index)
		{
			if (thread_index == k_prober_thread)
				return;

			thread_context_t& context = team.context(thread_index);

			bench_joblet_t* joblets = pool.thread_slice(thread_index);

			for (uint32_t index = 0; index < k_load_per_thread; ++index)
				tree.add(context, joblets[index], uint32_t(joblet_priority_t::low));
		});

	check_fast_path(state, team);

	for (auto _ : state)
	{
		const double seconds = team.run([&](uint32_t thread_index)
			{
				thread_context_t& context = team.context(thread_index);

				if (thread_index != k_prober_thread)
				{
					load_ops_by_thread[thread_index] += run_load_window(context, team, probe);
					return;
				}

				// After a timeout, the probe stays in the tree; spin until the deadline without new adds.
				if (!picked_up.load(std::memory_order_relaxed))
				{
					while (bench_clock_t::now() < team.deadline())
						;

					return;
				}

				if (!run_probe_window(context, team, probe, probe_priority, histograms[0]))
					picked_up.store(false, std::memory_order_relaxed);
			});

		state.SetIterationTime(seconds);
	}

	uint64_t total_load_ops = 0;
	for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
		total_load_ops += load_ops_by_thread[thread_index];

	// Confirms the pool stayed saturated with background work during the probe measurements.
	state.counters["background_ops"] = double(total_load_ops);

	// 1 when a probe timed out (expected for the low-priority control row).
	state.counters["timed_out"] = picked_up.load(std::memory_order_relaxed) ? 0.0 : 1.0;

	histograms[0].report(state);

	// Drain both the background population and any stranded probe before tree destruction.
	drain_tree(state, team);

	report_barrier_parks(state, team);
}

static void register_probe_sweep(benchmark::internal::Benchmark* bench)
{
	// Reserve one performance core for the dedicated prober thread.
	const int64_t max_loaders = std::max(int64_t(num_performance_cores()) - 1, int64_t(1));

	// Measure 1 loader (uncontended floor) and max_loaders (loaded pool); avoid duplicates on 2 cores.
	for (int64_t num_loaders : { int64_t(1), max_loaders })
	{
		for (int64_t priority = 0; priority < int64_t(k_num_priorities); ++priority)
			bench->Args({ num_loaders, priority });

		if (max_loaders == 1)
			break;
	}

	bench->ArgNames({ "loaders", "probe_priority" });
	bench->UseManualTime();
}

BENCHMARK(bm_priority_latency)->Apply(register_probe_sweep);

//////////////////////////////////////////////////////////////////////////

namespace
{
	// Runs the background loader loop through a steal policy for bm_priority_latency_steal.
	template<class policy_t>
	uint64_t run_policy_load_window(policy_t& policy, const worker_team_t& team, const probe_joblet_t& probe)
	{
		const bench_clock_t::time_point deadline = team.deadline();
		uint64_t num_ops = 0;

		do
		{
			for (uint32_t op_index = 0; op_index < k_ops_per_deadline_check; ++op_index)
			{
				joblet_t* joblet = policy.try_acquire();

				if (joblet == nullptr) [[unlikely]]
					continue;

				to_bench_joblet<bench_joblet_t>(joblet)->dispatch();

				if (joblet != static_cast<const joblet_t*>(&probe)) [[likely]]
					policy.publish(*joblet, joblet_priority_t::low);

				++num_ops;
			}
		} while (bench_clock_t::now() < deadline);

		return num_ops;
	}

	// Instantiates the steal policy for one arm and invokes fn; shared by both steal latency rows.
	template<class fn_t>
	uint64_t run_with_steal_policy(steal_arm_t arm, tree_t& tree, thread_context_t& context, const steal_setup_t& steal_setup,
		uint32_t thread_index, fn_t&& fn)
	{
		switch (arm)
		{
		case steal_arm_t::none:
		{
			auto policy = make_steal_policy<false, false>(tree, context, nullptr, thread_index);
			return fn(policy);
		}
		case steal_arm_t::every_subtree:
		{
			auto policy = make_steal_policy<true, false>(tree, context, &steal_setup, thread_index);
			return fn(policy);
		}
		case steal_arm_t::topology_timed_urgent:
		{
			auto policy = make_guarded_steal_policy<priority_guard_t::urgent_first>(tree, context, &steal_setup, thread_index);
			return fn(policy);
		}
		case steal_arm_t::topology_timed_periodic:
		{
			auto policy = make_guarded_steal_policy<priority_guard_t::periodic>(tree, context, &steal_setup, thread_index);
			return fn(policy);
		}
		default:
		{
			auto policy = make_steal_policy<true, true>(tree, context, &steal_setup, thread_index);
			return fn(policy);
		}
		}
	}
}

// Measures bm_priority_latency with the steal policies from bench_steal_policy.h on the loaders.
//
// Because every loader always holds local work, a tiered policy hits on its first tier and
// never widens. The probe sits outside almost every loader's first tier, so this row verifies
// that masked try_remove preserves priority order across tiers (see docs/details/steal_order_policies.md).
// The low-priority row is the control.
static void bm_priority_latency_steal(benchmark::State& state)
{
	const uint32_t num_loaders = uint32_t(state.range(0));
	const joblet_priority_t probe_priority = joblet_priority_t(state.range(1));
	const steal_arm_t arm = steal_arm_t(uint32_t(state.range(2)));
	const uint64_t widen = uint64_t(state.range(3));

	static constexpr uint32_t k_prober_thread = 0;
	const uint32_t num_threads = num_loaders + 1;

	steal_setup_t steal_setup;
	if (arm != steal_arm_t::none && !build_steal_setup(state, arm, widen, num_threads, steal_setup))
		return;

	tree_t tree(num_threads);

	worker_team_t team(num_threads, &tree);
	joblet_pool_t<bench_joblet_t> pool(num_threads, k_load_per_thread);

	std::vector<latency_histogram_t> histograms(1);
	probe_joblet_t probe;

	std::vector<uint64_t> load_ops_by_thread(num_threads, 0);
	std::atomic<bool> picked_up{ true };

	team.run([&](uint32_t thread_index)
		{
			if (thread_index == k_prober_thread)
				return;

			thread_context_t& context = team.context(thread_index);

			bench_joblet_t* joblets = pool.thread_slice(thread_index);

			for (uint32_t index = 0; index < k_load_per_thread; ++index)
				tree.add(context, joblets[index], uint32_t(joblet_priority_t::low));
		});

	check_fast_path(state, team);

	for (auto _ : state)
	{
		const double seconds = team.run([&](uint32_t thread_index)
			{
				thread_context_t& context = team.context(thread_index);

				if (thread_index != k_prober_thread)
				{
					load_ops_by_thread[thread_index] += run_with_steal_policy(arm, tree, context, steal_setup, thread_index,
						[&](auto& policy) { return run_policy_load_window(policy, team, probe); });
					return;
				}

				if (!picked_up.load(std::memory_order_relaxed))
				{
					while (bench_clock_t::now() < team.deadline())
						;

					return;
				}

				if (!run_probe_window(context, team, probe, probe_priority, histograms[0]))
					picked_up.store(false, std::memory_order_relaxed);
			});

		state.SetIterationTime(seconds);
	}

	uint64_t total_load_ops = 0;
	for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
		total_load_ops += load_ops_by_thread[thread_index];

	state.counters["background_ops"] = double(total_load_ops);
	state.counters["timed_out"] = picked_up.load(std::memory_order_relaxed) ? 0.0 : 1.0;

	histograms[0].report(state);

	drain_tree(state, team);

	report_barrier_parks(state, team);
}

static void register_probe_steal_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_loaders = std::max(int64_t(num_performance_cores()) - 1, int64_t(1));

	// Sweep half the machine (one thread per core on Zen+) and the full machine (both SMT threads).
	for (int64_t num_loaders : { (max_loaders + 1) / 2 - 1, max_loaders })
	{
		for (int64_t priority : { int64_t(joblet_priority_t::realtime), int64_t(joblet_priority_t::normal), int64_t(joblet_priority_t::low) })
		{
			bench->Args({ num_loaders, priority, int64_t(steal_arm_t::none), 0 });
			bench->Args({ num_loaders, priority, int64_t(steal_arm_t::every_subtree), 0 });
#if defined(_WIN32)
			bench->Args({ num_loaders, priority, int64_t(steal_arm_t::topology_timed), 250 });
			bench->Args({ num_loaders, priority, int64_t(steal_arm_t::topology_timed_urgent), 250 });
			bench->Args({ num_loaders, priority, int64_t(steal_arm_t::topology_timed_periodic), 250 });
#endif
		}
	}

	bench->ArgNames({ "loaders", "probe_priority", "steal", "widen" });
	bench->UseManualTime();
}

BENCHMARK(bm_priority_latency_steal)->Apply(register_probe_steal_sweep);

//////////////////////////////////////////////////////////////////////////

namespace
{
	// Padded counter on its own cache line so prober and loader writes do not contend.
	struct alignas(k_false_sharing_size) padded_counter_t
	{
		std::atomic<uint32_t> value{ 0 };
	};

	// Shared barrier state for bm_priority_latency_steal_idle. Counts are cumulative across cycles,
	// so cycle c completes when each counter reaches c * num_loaders.
	struct idle_cycle_state_t
	{
		padded_counter_t cycle;			// Prober writes c to start cycle c.
		padded_counter_t num_seen;		// Loaders that stopped idle removals for cycle c.
		padded_counter_t num_added;		// Loaders that added their own low joblet.
		padded_counter_t num_taken;		// Loaders that took a joblet back.
		padded_counter_t released;		// Prober writes c after its probe add to release loaders.
	};

	// Sentinel cycle value that terminates loader loops after the final probe.
	static constexpr uint32_t k_stop_cycle = ~0u;

	// Watchdog margin past the deadline to tolerate OS preemption of a loader during a cycle.
	static constexpr std::chrono::seconds k_cycle_limit{ 1 };

	// Spins until counter reaches target, or returns false if limit passes first.
	bool wait_for_count(const std::atomic<uint32_t>& counter, uint32_t target, bench_clock_t::time_point limit)
	{
		for (uint32_t spin_count = 0; counter.load(std::memory_order_acquire) < target; ++spin_count)
		{
			if ((spin_count & k_probe_clock_mask) == k_probe_clock_mask && bench_clock_t::now() > limit)
				return false;
		}

		return true;
	}

	// Loader loop for bm_priority_latency_steal_idle. Each cycle gives the loader one local joblet
	// and holds it until the prober adds the probe, so every loader becomes idle with the probe
	// already in the tree. Returns false if a cycle times out.
	template<class policy_t>
	bool run_idle_loader_window(policy_t& policy, idle_cycle_state_t& cycle_state, uint32_t num_loaders,
		bench_joblet_t& own_joblet, uint32_t& seen_cycle, bench_clock_t::time_point limit)
	{
		for (;;)
		{
			const uint32_t cycle = cycle_state.cycle.value.load(std::memory_order_acquire);

			if (cycle != seen_cycle) [[unlikely]]
			{
				if (cycle == k_stop_cycle)
					return true;

				seen_cycle = cycle;
				const uint32_t target = cycle * num_loaders;

				// Wait until all loaders leave the idle loop before any loader adds, so no idle
				// scan steals another loader's joblet.
				cycle_state.num_seen.value.fetch_add(1, std::memory_order_release);

				if (!wait_for_count(cycle_state.num_seen.value, target, limit))
					return false;

				// Wait until all loaders publish before any loader removes, so each loader takes
				// its own local joblet.
				policy.publish(own_joblet, joblet_priority_t::low);
				cycle_state.num_added.value.fetch_add(1, std::memory_order_release);

				if (!wait_for_count(cycle_state.num_added.value, target, limit))
					return false;

				// This hit resets a tiered steal policy back to its narrowest tier.
				joblet_t* joblet = nullptr;
				for (uint32_t spin_count = 0; joblet == nullptr; ++spin_count)
				{
					joblet = policy.try_acquire();

					if ((spin_count & k_probe_clock_mask) == k_probe_clock_mask && bench_clock_t::now() > limit)
						return false;
				}

				to_bench_joblet<bench_joblet_t>(joblet)->dispatch();
				cycle_state.num_taken.value.fetch_add(1, std::memory_order_release);

				// Hold until the prober adds the probe so the probe is live when the loader becomes idle.
				if (!wait_for_count(cycle_state.released.value, cycle, limit))
					return false;

				continue;
			}

			// Idle: only the probe exists in the tree.
			joblet_t* joblet = policy.try_acquire();

			if (joblet != nullptr) [[unlikely]]
				to_bench_joblet<bench_joblet_t>(joblet)->dispatch();
		}
	}

	// Prober loop for bm_priority_latency_steal_idle. Drives each cycle, adds the probe through
	// the producer context, releases loaders, and records add-to-dispatch latency.
	bool run_idle_probe_window(thread_context_t& producer_context, const worker_team_t& team, probe_joblet_t& probe,
		joblet_priority_t priority, idle_cycle_state_t& cycle_state, uint32_t num_loaders, uint32_t& cycle_number,
		latency_histogram_t& histogram)
	{
		tree_t& tree = *team.tree();

		const bench_clock_t::time_point stop_issuing = team.deadline() - k_probe_guard;
		const bench_clock_t::time_point limit = team.deadline() + k_cycle_limit;

		while (bench_clock_t::now() < stop_issuing)
		{
			probe.dispatched_ns.store(0, std::memory_order_relaxed);

			++cycle_number;
			cycle_state.cycle.value.store(cycle_number, std::memory_order_release);

			if (!wait_for_count(cycle_state.num_taken.value, cycle_number * num_loaders, limit))
				return false;

			const int64_t issued_ns = now_ns();

			tree.add(producer_context, probe, uint32_t(priority));

			// Add before release because add takes 800 to 1200 ns on Zen+ against idle root
			// readers, which exceeds the widest tier wait.
			cycle_state.released.value.store(cycle_number, std::memory_order_release);

			const int64_t dispatched_ns = wait_for_dispatch(probe, limit);

			if (dispatched_ns == 0) [[unlikely]]
				return false;

			histogram.add(double(dispatched_ns - issued_ns));
		}

		return true;
	}
}

// Measures urgent probe latency when every worker has just become idle on its first steal tier.
//
// An idle worker compares the probe against no local work, so a tiered policy must widen to a
// tier that includes the probe's subtree. The probe sits in an extra producer subtree that only
// the widest tier includes, and is already in the tree when loaders finish their local job.
//
// With deferred leaf clear enabled, each loader's local removal leaves a stale low-priority bit,
// which triggers the priority cross-check for urgent probes. Build with
// JOBLET_BENCH_DEFER_CACHED_LEAF_CLEAR=0 to isolate the tier-widen wait (see docs/graveyard/priority_mask_skip_tiers.md).
static void bm_priority_latency_steal_idle(benchmark::State& state)
{
	const uint32_t num_loaders = uint32_t(state.range(0));
	const joblet_priority_t probe_priority = joblet_priority_t(state.range(1));
	const steal_arm_t arm = steal_arm_t(uint32_t(state.range(2)));
	const uint64_t widen = uint64_t(state.range(3));

	static constexpr uint32_t k_prober_thread = 0;
	const uint32_t num_threads = num_loaders + 1;

	steal_setup_t steal_setup;
	if (arm != steal_arm_t::none && !build_steal_setup(state, arm, widen, num_threads, steal_setup))
		return;

	// Extra subtree for the producer, included only in the widest steal tier.
	const uint32_t producer_subtree = num_threads;
	tree_t tree(num_threads + 1);

	worker_team_t team(num_threads, &tree);

	// Declare after tree so producer_context flushes its free entries before tree destruction.
	thread_context_t producer_context(tree, producer_subtree);

	joblet_pool_t<bench_joblet_t> pool(num_threads, 1);

	std::vector<latency_histogram_t> histograms(1);
	probe_joblet_t probe;

	idle_cycle_state_t cycle_state;
	std::vector<uint32_t> seen_cycle_by_thread(num_threads, 0);
	uint32_t cycle_number = 0;
	std::atomic<bool> failed{ false };

	for (auto _ : state)
	{
		// Restore the last completed cycle in place of k_stop_cycle from the previous window.
		cycle_state.cycle.value.store(cycle_number, std::memory_order_relaxed);

		const double seconds = team.run([&](uint32_t thread_index)
			{
				if (thread_index != k_prober_thread)
				{
					thread_context_t& context = team.context(thread_index);
					bench_joblet_t& own_joblet = pool.thread_slice(thread_index)[0];
					const bench_clock_t::time_point limit = team.deadline() + k_cycle_limit;

					// Keep in a local during the window because vector elements share cache lines.
					uint32_t seen_cycle = seen_cycle_by_thread[thread_index];

					const uint64_t completed = run_with_steal_policy(arm, tree, context, steal_setup, thread_index,
						[&](auto& policy) { return uint64_t(run_idle_loader_window(policy, cycle_state, num_loaders, own_joblet, seen_cycle, limit)); });

					if (completed == 0) [[unlikely]]
						failed.store(true, std::memory_order_relaxed);

					seen_cycle_by_thread[thread_index] = seen_cycle;
					return;
				}

				if (!run_idle_probe_window(producer_context, team, probe, probe_priority, cycle_state, num_loaders, cycle_number, histograms[0]))
					failed.store(true, std::memory_order_relaxed);

				// Signal all loaders to exit their idle loops.
				cycle_state.cycle.value.store(k_stop_cycle, std::memory_order_release);
			});

		state.SetIterationTime(seconds);

		// Abort on cycle timeout because loaders no longer agree on the cycle counter.
		if (failed.load(std::memory_order_relaxed)) [[unlikely]]
		{
			state.SkipWithError("A cycle or a probe did not complete");
			break;
		}
	}

	histograms[0].report(state);

	drain_tree(state, team);

	report_barrier_parks(state, team);
}

static void register_probe_steal_idle_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_loaders = std::max(int64_t(num_performance_cores()) - 1, int64_t(1));

	// Use the same loader counts as bm_priority_latency_steal.
	for (int64_t num_loaders : { (max_loaders + 1) / 2 - 1, max_loaders })
	{
		for (int64_t priority : { int64_t(joblet_priority_t::realtime), int64_t(joblet_priority_t::normal), int64_t(joblet_priority_t::low) })
		{
			bench->Args({ num_loaders, priority, int64_t(steal_arm_t::none), 0 });
			bench->Args({ num_loaders, priority, int64_t(steal_arm_t::every_subtree), 0 });
			bench->Args({ num_loaders, priority, int64_t(steal_arm_t::own_then_every_timed), 250 });
#if defined(_WIN32)
			bench->Args({ num_loaders, priority, int64_t(steal_arm_t::topology_timed), 250 });
			bench->Args({ num_loaders, priority, int64_t(steal_arm_t::topology_timed_urgent), 250 });
			bench->Args({ num_loaders, priority, int64_t(steal_arm_t::topology_timed_periodic), 250 });
#endif
		}
	}

	bench->ArgNames({ "loaders", "probe_priority", "steal", "widen" });
	bench->UseManualTime();
}

BENCHMARK(bm_priority_latency_steal_idle)->Apply(register_probe_steal_idle_sweep);

//////////////////////////////////////////////////////////////////////////

// High-priority joblets resident per worker in the boost and starved-removal benchmarks.
static constexpr uint32_t k_boost_stream_per_thread = 64;

// Low-priority joblets resident per worker on the fast path (fits within one 200 ms window at 1/ms).
static constexpr uint32_t k_boost_low_per_thread = 16;

// Overflow population: fills every subtree and leaves 256 low joblets per worker on spill lists.
static constexpr uint32_t k_boost_overflow_low_per_thread = k_num_joblets_per_subtree - k_boost_stream_per_thread + 256;

// Heartbeat interval for boost_n, to match a 1 ms timer thread.
static constexpr std::chrono::microseconds k_boost_period{ 1000 };

namespace
{
	// Joblet that tracks its last add timestamp and dispatch count for starvation age metrics.
	// Both high and low joblets use this type so the worker loop differs only by the is_low test.
	struct alignas(k_false_sharing_size) aged_joblet_t : joblet_t
	{
		// Last add timestamp. Atomic relaxed because the heartbeat reads it at window end with no order need.
		std::atomic<int64_t> added_ns{ 0 };

		// Dispatch count. Only the worker that holds the joblet writes it; read after all windows end.
		uint32_t num_dispatches = 0;

		bool is_low = false;
	};

	// Worker loop that removes joblets and re-adds high work at high and low work at low.
	// Records each low joblet's wait duration since its last add.
	template<class tree_type>
	uint64_t run_boosted_load_window(typename basic_worker_team_t<tree_type>::context_type& context, const basic_worker_team_t<tree_type>& team,
		std::vector<int64_t>& out_ages_ns, uint64_t& out_num_low)
	{
		tree_type& tree = *team.tree();

		const bench_clock_t::time_point deadline = team.deadline();
		uint64_t num_ops = 0;

		do
		{
			for (uint32_t op_index = 0; op_index < k_ops_per_deadline_check; ++op_index)
			{
				joblet_t* joblet = tree.try_remove(context);

				// Do not retry misses here; the loop ends at the deadline.
				if (joblet == nullptr) [[unlikely]]
					continue;

				aged_joblet_t* aged = static_cast<aged_joblet_t*>(joblet);

				if (aged->is_low) [[unlikely]]
				{
					// Reuse one clock read as both the end of this wait and the start of the next.
					const int64_t dispatched_ns = now_ns();

					out_ages_ns.push_back(dispatched_ns - aged->added_ns.load(std::memory_order_relaxed));
					aged->added_ns.store(dispatched_ns, std::memory_order_relaxed);
					++aged->num_dispatches;

					tree.add(context, *joblet, uint32_t(joblet_priority_t::low));
					++out_num_low;
				}
				else
				{
					tree.add(context, *joblet, uint32_t(joblet_priority_t::high));
				}

				++num_ops;
			}
		} while (bench_clock_t::now() < deadline);

		return num_ops;
	}

	// Heartbeat loop that spins on the clock and calls boost_n once per k_boost_period.
	// The control (num_boosted_per_tick == 0) spins without boost_n to occupy the same core.
	template<class tree_type>
	void run_heartbeat_window(tree_type& tree, typename tree_type::boost_context_t& boost_context, const basic_worker_team_t<tree_type>& team,
		uint32_t num_boosted_per_tick, uint64_t& out_num_boosted, uint64_t& out_num_ticks)
	{
		const bench_clock_t::time_point deadline = team.deadline();
		bench_clock_t::time_point next_tick = bench_clock_t::now() + k_boost_period;

		while (true)
		{
			const bench_clock_t::time_point now = bench_clock_t::now();

			if (now >= deadline)
				break;

			if (now < next_tick)
			{
				cpu_relax();
				continue;
			}

			// Advance from the scheduled tick rather than now so a late tick does not drift future ticks.
			next_tick += k_boost_period;
			++out_num_ticks;

			if (num_boosted_per_tick != 0)
				out_num_boosted += tree.boost_n(boost_context, num_boosted_per_tick);
		}
	}

	// Returns the percentile at fraction from a sorted nanosecond vector in ms, or 0 if empty.
	double age_percentile_ms(const std::vector<int64_t>& sorted_ages_ns, double fraction)
	{
		if (sorted_ages_ns.empty())
			return 0.0;

		const size_t index = std::min(size_t(fraction * double(sorted_ages_ns.size())), sorted_ages_ns.size() - 1);
		return double(sorted_ages_ns[index]) / 1.0e6;
	}
}

//////////////////////////////////////////////////////////////////////////

// Measures how long starved low-priority work waits under heartbeat boosts or starved removals.
//
// Each worker saturates its subtree with high-priority work and also holds low-priority work
// in the same subtree (so boosted or starved work competes locally). Thread 0 acts as the
// heartbeat on a dedicated core and aliases a worker subtree without removals.
//
// Sweeps a fast-path low population (16 per worker) and an overflow population (256 spilled
// per worker). boosted:0 (or period:0) is the control.
//
// Counters:
//  * low_per_ms: dispatched low joblets per millisecond (the starvation floor).
//  * age_p50_ms, age_p99_ms, age_max_ms: add-to-dispatch wait of dispatched low joblets.
//  * oldest_ms: maximum age of any low joblet still resident at window end.
//  * boosted_per_ms: total joblets raised by boost_n per millisecond.
//  * low_coverage_pct: share of low joblets dispatched at least once.
//  * max_spilled: peak spilled joblets observed at window end.
template<class tree_type>
static void run_priority_boost_row(benchmark::State& state, uint32_t num_boosted_per_tick, uint32_t starved_period)
{
	const uint32_t num_workers = uint32_t(state.range(0));
	const uint32_t num_low_per_thread = uint32_t(state.range(2));
	const uint32_t num_joblets_per_thread = k_boost_stream_per_thread + num_low_per_thread;
	const bool overflows = num_joblets_per_thread > k_num_joblets_per_subtree;

	// Thread 0 is the heartbeat; allocate one subtree per worker so every subtree has a drainer.
	static constexpr uint32_t k_heartbeat_thread = 0;
	const uint32_t num_threads = num_workers + 1;

	tree_type tree(num_workers);

	basic_worker_team_t<tree_type> team(num_threads, &tree);
	joblet_pool_t<aged_joblet_t> pool(num_threads, num_joblets_per_thread);

	typename tree_type::boost_context_t boost_context(tree);

	// Configure each worker's starved-removal period before the first round publishes it.
	if constexpr (tree_type::settings_type::k_starved_removal_period != 0)
	{
		for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
			team.context(thread_index).set_starved_removal_period(starved_period);
	}
	else
	{
		(void)starved_period;
	}

	// Untimed seed: each worker populates its own subtree; the heartbeat seeds nothing.
	team.run([&](uint32_t thread_index)
		{
			if (thread_index == k_heartbeat_thread)
				return;

			auto& context = team.context(thread_index);
			aged_joblet_t* joblets = pool.thread_slice(thread_index);

			for (uint32_t index = 0; index < k_boost_stream_per_thread; ++index)
				tree.add(context, joblets[index], uint32_t(joblet_priority_t::high));

			const int64_t added_ns = now_ns();

			for (uint32_t index = k_boost_stream_per_thread; index < num_joblets_per_thread; ++index)
			{
				joblets[index].is_low = true;
				joblets[index].added_ns.store(added_ns, std::memory_order_relaxed);

				tree.add(context, joblets[index], uint32_t(joblet_priority_t::low));
			}
		});

	// Check fast path only on the non-overflow population; overflow spills by design.
	if (!overflows)
		check_fast_path(state, team);

	bench_accumulator_t accumulator;

	// Per-thread age vectors prevent cache-line contention; reserve enough for the largest budget.
	std::vector<std::vector<int64_t>> ages_by_thread(num_threads);
	std::vector<uint64_t> ops_by_thread(num_threads, 0);
	std::vector<uint64_t> low_by_thread(num_threads, 0);

	for (std::vector<int64_t>& ages : ages_by_thread)
		ages.reserve(256 * 1024);

	uint64_t num_boosted = 0;
	uint64_t num_ticks = 0;
	int64_t oldest_ns = 0;
	uint32_t max_spilled = 0;
	uint64_t previous_total_ops = 0;

	for (auto _ : state)
	{
		const double seconds = team.run([&](uint32_t thread_index)
			{
				if (thread_index != k_heartbeat_thread)
				{
					ops_by_thread[thread_index] += run_boosted_load_window<tree_type>(team.context(thread_index), team,
						ages_by_thread[thread_index], low_by_thread[thread_index]);
					return;
				}

				run_heartbeat_window<tree_type>(tree, boost_context, team, num_boosted_per_tick, num_boosted, num_ticks);

				// Measure the oldest resident low joblet on the heartbeat thread so the main thread
				// stays off joblet cache lines.
				const int64_t closed_ns = now_ns();

				for (uint32_t worker_index = 1; worker_index < num_threads; ++worker_index)
				{
					const aged_joblet_t* joblets = pool.thread_slice(worker_index);

					for (uint32_t index = k_boost_stream_per_thread; index < num_joblets_per_thread; ++index)
						oldest_ns = std::max(oldest_ns, closed_ns - joblets[index].added_ns.load(std::memory_order_relaxed));
				}
			});

		uint64_t total_ops = 0;
		for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
			total_ops += ops_by_thread[thread_index];

		state.SetIterationTime(seconds);
		accumulator.add(seconds, total_ops - previous_total_ops);
		previous_total_ops = total_ops;

		// Read via last_round_stats so the main thread touches no tree lines.
		max_spilled = std::max(max_spilled, team.last_round_stats().num_spilled_joblets);
	}

	std::vector<int64_t> ages_ns;
	uint64_t num_low = 0;

	for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
	{
		ages_ns.insert(ages_ns.end(), ages_by_thread[thread_index].begin(), ages_by_thread[thread_index].end());
		num_low += low_by_thread[thread_index];
	}

	std::sort(ages_ns.begin(), ages_ns.end());

	const double total_ms = accumulator.total_seconds * 1.0e3;

	state.counters["low_per_ms"] = total_ms > 0.0 ? double(num_low) / total_ms : 0.0;
	state.counters["age_p50_ms"] = age_percentile_ms(ages_ns, 0.50);
	state.counters["age_p99_ms"] = age_percentile_ms(ages_ns, 0.99);
	state.counters["age_max_ms"] = ages_ns.empty() ? 0.0 : double(ages_ns.back()) / 1.0e6;
	state.counters["oldest_ms"] = double(oldest_ns) / 1.0e6;
	state.counters["boosted_per_ms"] = total_ms > 0.0 ? double(num_boosted) / total_ms : 0.0;

	// Confirms the heartbeat kept its 1 ms period without OS preemption.
	state.counters["ticks_per_ms"] = total_ms > 0.0 ? double(num_ticks) / total_ms : 0.0;

	// Count coverage after all windows close and no worker writes to joblets.
	uint32_t num_low_dispatched = 0;

	for (uint32_t worker_index = 1; worker_index < num_threads; ++worker_index)
	{
		const aged_joblet_t* joblets = pool.thread_slice(worker_index);

		for (uint32_t index = k_boost_stream_per_thread; index < num_joblets_per_thread; ++index)
			num_low_dispatched += joblets[index].num_dispatches != 0 ? 1 : 0;
	}

	state.counters["low_coverage_pct"] = 100.0 * double(num_low_dispatched) / double(num_workers * num_low_per_thread);
	state.counters["max_spilled"] = double(max_spilled);

	if (!overflows)
		check_fast_path(state, team);

	drain_tree(state, team);

	report_barrier_parks(state, team);
	accumulator.report(state);
}

static void bm_priority_boost(benchmark::State& state)
{
	run_priority_boost_row<tree_t>(state, uint32_t(state.range(1)), 0);
}

static void register_boost_sweep(benchmark::internal::Benchmark* bench)
{
	// Reserve one performance core for the dedicated heartbeat thread.
	const int64_t max_workers = std::max(int64_t(num_performance_cores()) - 1, int64_t(1));

	// Sweep 1 worker (floor) and max_workers (loaded); use larger boost budgets for overflow.
	for (int64_t num_workers : { int64_t(1), max_workers })
	{
		for (int64_t num_boosted_per_tick : { 0, 1, 4, 16 })
			bench->Args({ num_workers, num_boosted_per_tick, k_boost_low_per_thread });

		for (int64_t num_boosted_per_tick : { 0, 16, 256 })
			bench->Args({ num_workers, num_boosted_per_tick, k_boost_overflow_low_per_thread });

		if (max_workers == 1)
			break;
	}

	bench->ArgNames({ "workers", "boosted", "low" });
	bench->UseManualTime();
}

BENCHMARK(bm_priority_boost)->Apply(register_boost_sweep);

//////////////////////////////////////////////////////////////////////////

namespace
{
	// Tree configuration with starved removal enabled; each row overrides the per-context period.
	struct starved_bench_settings_t : bench_settings_t
	{
		static constexpr uint32_t k_starved_removal_period = 64;
	};

	using starved_tree_t = joblet_tree_t<4, starved_bench_settings_t>;
}

// Measures starved-work wait when each worker performs a starved removal once per period.
//
// Reuses the workload and counters of bm_priority_boost with the heartbeat idle.
// period:0 is the control: it pays the per-removal countdown cost without starved removals.
static void bm_priority_starved(benchmark::State& state)
{
	run_priority_boost_row<starved_tree_t>(state, 0, uint32_t(state.range(1)));
}

static void register_starved_sweep(benchmark::internal::Benchmark* bench)
{
	// Reserve one performance core for the heartbeat thread to match bm_priority_boost.
	const int64_t max_workers = std::max(int64_t(num_performance_cores()) - 1, int64_t(1));

	// Sweep periods >= 1000 so low-dispatch clock reads do not dominate throughput.
	// Avoid multiples of 256 (the overflow spill list length), which lock onto one spilled joblet
	// per worker (see docs/details/starved_removal.md).
	for (int64_t num_workers : { int64_t(1), max_workers })
	{
		for (int64_t period : { 0, 1000, 10000, 100000 })
			bench->Args({ num_workers, period, k_boost_low_per_thread });

		for (int64_t period : { 0, 1000, 10000, 100000 })
			bench->Args({ num_workers, period, k_boost_overflow_low_per_thread });

		if (max_workers == 1)
			break;
	}

	bench->ArgNames({ "workers", "period", "low" });
	bench->UseManualTime();
}

BENCHMARK(bm_priority_starved)->Apply(register_starved_sweep);

//////////////////////////////////////////////////////////////////////////
// Tick phase priorities
//
// Measures the phased frame layout (see docs/benchmarks/priorities.md): realtime, high,
// two tiers (high and normal) per phase, render, and low (4 + 2P priorities for P phases).
// The caller maps roles to priority indices; the tree sees only plain priority numbers.

namespace
{
	// Logical joblet roles mapped to priority indices by each phase layout.
	enum class phase_role_t : uint8_t
	{
		realtime,
		high,
		current_high,
		current_normal,
		next_high,
		next_normal,
		render,
		low,
	};

	// 16-slot role draw for phase benchmarks: most work in current phase, look-ahead in next, render below.
	constexpr phase_role_t k_phase_role_mix[k_mix_period] =
	{
		phase_role_t::realtime,
		phase_role_t::high,
		phase_role_t::current_high, phase_role_t::current_high,
		phase_role_t::current_normal, phase_role_t::current_normal, phase_role_t::current_normal,
		phase_role_t::current_normal, phase_role_t::current_normal,
		phase_role_t::next_high,
		phase_role_t::next_normal, phase_role_t::next_normal,
		phase_role_t::render, phase_role_t::render,
		phase_role_t::low, phase_role_t::low,
	};

	// Role draw for bm_priority_render_share with render and low removed so strict priority never
	// drains render work on its own.
	constexpr phase_role_t k_phase_role_mix_no_render[k_mix_period] =
	{
		phase_role_t::realtime,
		phase_role_t::high,
		phase_role_t::current_high, phase_role_t::current_high, phase_role_t::current_high,
		phase_role_t::current_normal, phase_role_t::current_normal, phase_role_t::current_normal,
		phase_role_t::current_normal, phase_role_t::current_normal, phase_role_t::current_normal,
		phase_role_t::current_normal, phase_role_t::current_normal,
		phase_role_t::next_high,
		phase_role_t::next_normal, phase_role_t::next_normal,
	};

	// Maps a role to a priority index. num_phases == 0 is the 4-priority control with phases folded away.
	constexpr uint32_t phase_role_priority(phase_role_t role, uint32_t num_phases, uint32_t current_phase)
	{
		if (num_phases == 0)
		{
			switch (role)
			{
			case phase_role_t::realtime:		return 0;
			case phase_role_t::high:			return 1;
			case phase_role_t::current_high:	return 1;
			case phase_role_t::next_high:		return 1;
			case phase_role_t::current_normal:	return 2;
			case phase_role_t::next_normal:		return 2;
			case phase_role_t::render:			return 2;
			case phase_role_t::low:				return 3;
			}
		}

		switch (role)
		{
		case phase_role_t::realtime:		return 0;
		case phase_role_t::high:			return 1;
		case phase_role_t::current_high:	return 2 + (2 * current_phase);
		case phase_role_t::current_normal:	return 3 + (2 * current_phase);
		case phase_role_t::next_high:		return 4 + (2 * current_phase);
		case phase_role_t::next_normal:		return 5 + (2 * current_phase);
		case phase_role_t::render:			return 2 + (2 * num_phases);
		case phase_role_t::low:				return 3 + (2 * num_phases);
		}

		return 0;
	}

	constexpr uint32_t phase_num_priorities(uint32_t num_phases)
	{
		return num_phases == 0 ? 4 : 4 + (2 * num_phases);
	}

	// Priority draw table as uint32_t indices (joblet_priority_t covers only 4-priority trees).
	struct phase_mix_t
	{
		uint32_t slots[k_mix_period];
	};

	phase_mix_t make_phase_mix(const phase_role_t (&roles)[k_mix_period], uint32_t num_phases, uint32_t current_phase)
	{
		phase_mix_t mix = {};

		for (uint32_t slot_index = 0; slot_index < k_mix_period; ++slot_index)
			mix.slots[slot_index] = phase_role_priority(roles[slot_index], num_phases, current_phase);

		return mix;
	}

	// Uniform control mix: puts every add at current_normal (deep in the walk for late phases).
	phase_mix_t make_uniform_phase_mix(uint32_t num_phases, uint32_t current_phase)
	{
		phase_mix_t mix = {};

		for (uint32_t slot_index = 0; slot_index < k_mix_period; ++slot_index)
			mix.slots[slot_index] = phase_role_priority(phase_role_t::current_normal, num_phases, current_phase);

		return mix;
	}

	// Bitmask of priorities active for the current phase (excludes retired and distant future phases).
	uint32_t make_live_phase_mask(uint32_t num_phases, uint32_t current_phase)
	{
		uint32_t live_mask = 0;

		for (phase_role_t role : k_phase_role_mix)
			live_mask |= 1U << phase_role_priority(role, num_phases, current_phase);

		return live_mask;
	}

	uint32_t draw_phase_priority(const phase_mix_t& mix, uint32_t& random_state)
	{
		return mix.slots[next_random(random_state) % k_mix_period];
	}

	// Tree type for a given priority count; phase_tree_t<4> matches tree_t.
	template<uint32_t num_priorities>
	using phase_tree_t = joblet_tree_t<num_priorities, bench_settings_t>;

	// Per-worker masked-walk counters on separate cache lines.
	struct alignas(k_false_sharing_size) masked_walk_counts_t
	{
		uint64_t num_masked = 0;
		uint64_t num_masked_misses = 0;
	};

	// Steady-state loop for arbitrary priority counts. When is_masked is true, tries try_remove
	// with live_mask first to skip retired phases, then falls back to the unmasked walk on miss.
	// is_masked is a template parameter so the default arm pays no branch cost.
	template<class tree_type, bool is_masked>
	uint64_t run_phase_window(typename tree_type::thread_context_t& context, const basic_worker_team_t<tree_type>& team,
		const phase_mix_t& mix, uint32_t live_mask, uint32_t& random_state, uint32_t& out_max_retries,
		masked_walk_counts_t& out_counts)
	{
		tree_type& tree = *team.tree();

		const bench_clock_t::time_point deadline = team.deadline();
		uint64_t num_ops = 0;
		uint32_t max_retries = 0;

		// Keep in locals during the window to avoid cache-line contention.
		uint64_t num_masked = 0;
		uint64_t num_masked_misses = 0;

		do
		{
			for (uint32_t op_index = 0; op_index < k_ops_per_deadline_check; ++op_index)
			{
				joblet_t* joblet = nullptr;
				uint32_t attempt = 0;

				for (; joblet == nullptr; ++attempt)
				{
					if (attempt >= k_mixed_starvation_attempts) [[unlikely]]
						return k_starved;

					if constexpr (is_masked)
					{
						++num_masked;
						joblet = tree.try_remove(context, live_mask);

						if (joblet == nullptr)
						{
							++num_masked_misses;
							joblet = tree.try_remove(context);
						}
					}
					else
					{
						(void)live_mask;
						joblet = tree.try_remove(context);
					}
				}

				max_retries = std::max(max_retries, attempt - 1);

				to_bench_joblet<bench_joblet_t>(joblet)->dispatch();

				// Draw a fresh priority per add (see run_mixed_window).
				tree.add(context, *joblet, draw_phase_priority(mix, random_state));
				++num_ops;
			}
		} while (bench_clock_t::now() < deadline);

		out_max_retries = std::max(out_max_retries, max_retries);
		out_counts.num_masked += num_masked;
		out_counts.num_masked_misses += num_masked_misses;

		return num_ops;
	}

	template<class tree_type, bool is_masked>
	void run_phase_row(benchmark::State& state, uint32_t num_threads, uint32_t num_phases, uint32_t current_phase, bool is_uniform)
	{
		using context_type = typename tree_type::thread_context_t;
		using stats_type = typename tree_type::tree_stats_t;

		const phase_mix_t mix = is_uniform ? make_uniform_phase_mix(num_phases, current_phase)
			: make_phase_mix(k_phase_role_mix, num_phases, current_phase);
		const uint32_t live_mask = make_live_phase_mask(num_phases, current_phase);

		tree_type tree(num_threads);

		basic_worker_team_t<tree_type> team(num_threads, &tree);
		joblet_pool_t<bench_joblet_t> pool(num_threads, k_working_set_per_thread);
		bench_accumulator_t accumulator;

		std::vector<padded_random_state_t> random_states(num_threads);
		for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
			random_states[thread_index].value = 0x9e3779b9u + (thread_index * 0x85ebca6bu);

		// Untimed seed to match bm_priority_mix.
		team.run([&](uint32_t thread_index)
			{
				context_type& context = team.context(thread_index);

				bench_joblet_t* joblets = pool.thread_slice(thread_index);
				uint32_t& random_state = random_states[thread_index].value;

				for (uint32_t index = 0; index < k_working_set_per_thread; ++index)
					tree.add(context, joblets[index], draw_phase_priority(mix, random_state));
			});

		check_fast_path(state, team);

		std::atomic<bool> starved{false};
		std::vector<uint64_t> ops_by_thread(num_threads, 0);
		std::vector<uint32_t> max_retries_by_thread(num_threads, 0);
		std::vector<masked_walk_counts_t> masked_counts(num_threads);
		uint64_t previous_total_ops = 0;

		for (auto _ : state)
		{
			const double seconds = team.run([&](uint32_t thread_index)
				{
					context_type& context = team.context(thread_index);

					const uint64_t num_ops = run_phase_window<tree_type, is_masked>(context, team, mix, live_mask,
						random_states[thread_index].value, max_retries_by_thread[thread_index], masked_counts[thread_index]);

					if (num_ops == k_starved) [[unlikely]]
						starved.store(true, std::memory_order_relaxed);
					else
						ops_by_thread[thread_index] += num_ops;
				});

			uint64_t total_ops = 0;
			for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
				total_ops += ops_by_thread[thread_index];

			state.SetIterationTime(seconds);
			accumulator.add(seconds, total_ops - previous_total_ops);
			previous_total_ops = total_ops;
		}

		if (starved.load(std::memory_order_relaxed))
			state.SkipWithError("A thread starved, even against the raised budget these rows carry");

		uint32_t max_retries = 0;
		for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
			max_retries = std::max(max_retries, max_retries_by_thread[thread_index]);

		state.counters["max_retries"] = double(max_retries);

		// Share of masked calls that missed and fell back to the unmasked walk.
		if constexpr (is_masked)
		{
			uint64_t num_masked = 0;
			uint64_t num_masked_misses = 0;

			for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
			{
				num_masked += masked_counts[thread_index].num_masked;
				num_masked_misses += masked_counts[thread_index].num_masked_misses;
			}

			state.counters["masked_miss_pct"] = num_masked != 0 ? 100.0 * double(num_masked_misses) / double(num_masked) : 0.0;
		}

		// Report settled resident shares by role (omitted for the 4-priority control where roles fold).
		if (num_phases != 0 && !is_uniform)
		{
			const stats_type stats = team.last_round_stats();
			const double num_resident = double(std::max(stats.num_total_joblets, 1u));

			const auto resident_pct = [&](std::initializer_list<phase_role_t> roles)
			{
				uint32_t num_joblets = 0;
				for (phase_role_t role : roles)
					num_joblets += stats.num_joblets[phase_role_priority(role, num_phases, current_phase)];

				return 100.0 * double(num_joblets) / num_resident;
			};

			state.counters["resident_current_pct"] = resident_pct({ phase_role_t::current_high, phase_role_t::current_normal });
			state.counters["resident_next_pct"] = resident_pct({ phase_role_t::next_high, phase_role_t::next_normal });
			state.counters["resident_render_pct"] = resident_pct({ phase_role_t::render });
			state.counters["resident_low_pct"] = resident_pct({ phase_role_t::low });
		}

		state.counters["thread_cv"] = coefficient_of_variation(ops_by_thread.data(), num_threads);

		check_fast_path(state, team);
		drain_tree(state, team);

		report_barrier_parks(state, team);
		accumulator.report(state);
	}
}

// Measures how mixed-workload throughput scales with priority count and retired phases.
//
// Axes:
//  * priorities: 4 (control with phases folded), 8 (2 phases), 10 (3 phases), 14 (5 phases).
//  * phase: current phase index; phase 0 puts live work at the top, while later phases put
//    retired empty priorities above live work.
//  * mix: 0 is uniform current_normal (control); 1 is the 8-role phase mix.
//  * walk: 0 is the default walk; 1 tries live_mask first to skip retired phases (10 and 14
//    priorities only). masked_miss_pct reports fallback frequency.
static void bm_priority_phase(benchmark::State& state)
{
	const uint32_t num_threads = uint32_t(state.range(0));
	const uint32_t num_priorities = uint32_t(state.range(1));
	const uint32_t current_phase = uint32_t(state.range(2));
	const bool is_uniform = state.range(3) == 0;
	const bool is_masked = state.range(4) != 0;

	const uint32_t num_phases = num_priorities == 4 ? 0 : (num_priorities - 4) / 2;

	switch (num_priorities)
	{
	case 4:		run_phase_row<phase_tree_t<4>, false>(state, num_threads, num_phases, current_phase, is_uniform); break;
	case 8:		run_phase_row<phase_tree_t<8>, false>(state, num_threads, num_phases, current_phase, is_uniform); break;
	case 10:
		if (is_masked)
			run_phase_row<phase_tree_t<10>, true>(state, num_threads, num_phases, current_phase, is_uniform);
		else
			run_phase_row<phase_tree_t<10>, false>(state, num_threads, num_phases, current_phase, is_uniform);
		break;
	case 14:
		if (is_masked)
			run_phase_row<phase_tree_t<14>, true>(state, num_threads, num_phases, current_phase, is_uniform);
		else
			run_phase_row<phase_tree_t<14>, false>(state, num_threads, num_phases, current_phase, is_uniform);
		break;
	default:	state.SkipWithError("No tree is built for this count of priorities"); break;
	}
}

static void register_phase_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_threads = int64_t(num_performance_cores());

	// (num_phases, current_phase) pairs. Two phases allow only phase 0 because look-ahead needs a next phase.
	constexpr int64_t k_layouts[][2] = { { 0, 0 }, { 2, 0 }, { 3, 0 }, { 3, 1 }, { 5, 0 }, { 5, 3 } };

	for (const auto& layout : k_layouts)
	{
		const int64_t num_priorities = int64_t(phase_num_priorities(uint32_t(layout[0])));

		// Enable the masked walk at 3 and 5 phases only, where retired phases exist.
		const int64_t max_walk = layout[0] >= 3 ? 1 : 0;

		for (int64_t walk = 0; walk <= max_walk; ++walk)
		{
			for (int64_t num_threads = 1; num_threads <= max_threads; ++num_threads)
				bench->Args({ num_threads, num_priorities, layout[1], 1, walk });

			// Run the uniform control at 1 thread and max_threads only.
			bench->Args({ 1, num_priorities, layout[1], 0, walk });
			if (max_threads > 1)
				bench->Args({ max_threads, num_priorities, layout[1], 0, walk });
		}
	}

	bench->ArgNames({ "threads", "priorities", "phase", "mix", "walk" });
	bench->UseManualTime();
}

BENCHMARK(bm_priority_phase)->Apply(register_phase_sweep);

//////////////////////////////////////////////////////////////////////////

namespace
{
	// Uses 3 phases at phase 0 (10 priorities, render at index 8).
	constexpr uint32_t k_render_num_phases = 3;
	using render_tree_t = phase_tree_t<phase_num_priorities(k_render_num_phases)>;
	using render_context_t = render_tree_t::thread_context_t;

	constexpr uint32_t k_render_priority = phase_role_priority(phase_role_t::render, k_render_num_phases, 0);
	constexpr uint32_t k_render_mask = 1U << k_render_priority;

	// Use 64 ns buckets (1 ms range) because render waits span microseconds and the clock ticks at 41.67 ns.
	constexpr double k_render_bucket_ns = 64.0;

	// Render joblet that records its last add timestamp; identified from phase work by address range.
	struct alignas(k_false_sharing_size) render_joblet_t : bench_joblet_t
	{
		int64_t added_ns = 0;
	};

	// Per-worker counters on separate cache lines.
	struct alignas(k_false_sharing_size) render_counts_t
	{
		uint64_t num_removals = 0;
		uint64_t num_render = 0;
		uint64_t num_masked = 0;
		uint64_t num_masked_misses = 0;
		uint64_t num_carried = 0;
		uint32_t max_retries = 0;
	};

	// Worker loop for bm_priority_render_share. render_context handles masked render removals and
	// render adds (either the worker's own context or a dedicated second context on the same subtree).
	uint64_t run_render_window(render_context_t& context, render_context_t& render_context, const basic_worker_team_t<render_tree_t>& team,
		const phase_mix_t& mix, uint32_t share_period, uintptr_t render_begin, uintptr_t render_num_bytes,
		int64_t window_start_ns, uint32_t& random_state, latency_histogram_t& histogram, render_counts_t& counts)
	{
		render_tree_t& tree = *team.tree();

		const bench_clock_t::time_point deadline = team.deadline();
		uint64_t num_ops = 0;
		uint32_t turn = 0;

		// Keep in locals during the window to avoid cache-line contention.
		uint64_t num_render = 0;
		uint64_t num_masked = 0;
		uint64_t num_masked_misses = 0;
		uint64_t num_carried = 0;
		uint32_t max_retries = 0;

		do
		{
			for (uint32_t op_index = 0; op_index < k_ops_per_deadline_check; ++op_index)
			{
				joblet_t* joblet = nullptr;

				// On every share_period-th removal, request render work via k_render_mask before the default walk.
				if (share_period != 0 && ++turn == share_period)
				{
					turn = 0;
					++num_masked;

					joblet = tree.try_remove(render_context, k_render_mask);
					if (joblet == nullptr)
						++num_masked_misses;
				}

				for (uint32_t attempt = 0; joblet == nullptr; ++attempt)
				{
					if (attempt >= k_mixed_starvation_attempts) [[unlikely]]
						return k_starved;

					joblet = tree.try_remove(context);
					max_retries = std::max(max_retries, attempt);
				}

				if (reinterpret_cast<uintptr_t>(joblet) - render_begin < render_num_bytes)
				{
					// Record render wait duration and re-add at render priority.
					render_joblet_t* render = static_cast<render_joblet_t*>(to_bench_joblet<bench_joblet_t>(joblet));
					const int64_t removed_ns = now_ns();

					// Skip joblets added before this window so inter-window harness gaps do not skew the histogram.
					if (render->added_ns >= window_start_ns)
						histogram.add(double(removed_ns - render->added_ns) / k_render_bucket_ns);
					else
						++num_carried;

					render->added_ns = removed_ns;
					tree.add(render_context, *joblet, k_render_priority);
					++num_render;
				}
				else
				{
					to_bench_joblet<bench_joblet_t>(joblet)->dispatch();
					tree.add(context, *joblet, draw_phase_priority(mix, random_state));
				}

				++num_ops;
			}
		} while (bench_clock_t::now() < deadline);

		counts.num_removals += num_ops;
		counts.num_render += num_render;
		counts.num_masked += num_masked;
		counts.num_masked_misses += num_masked_misses;
		counts.num_carried += num_carried;
		counts.max_retries = std::max(counts.max_retries, max_retries);

		return num_ops;
	}
}

// Measures render-work wait time behind saturated phase work when each worker takes one
// masked render removal every k removals, plus the throughput cost to phase work.
//
// Axes:
//  * share: 0 is the strict-order control; 16, 64, 256 request render work once per share removals.
//  * render: 0 measures the cost of a missed masked call; 1 and 4 measure active render queues.
//  * context: 0 shares the worker's context; 1 uses a second context on the same subtree so
//    phase removals do not pin the descent bias to one lane and starve other render joblets.
static void bm_priority_render_share(benchmark::State& state)
{
	const uint32_t num_workers = uint32_t(state.range(0));
	const uint32_t share_period = uint32_t(state.range(1));
	const uint32_t num_render_per_worker = uint32_t(state.range(2));
	const bool has_render_context = state.range(3) != 0;

	const phase_mix_t mix = make_phase_mix(k_phase_role_mix_no_render, k_render_num_phases, 0);

	render_tree_t tree(num_workers);

	basic_worker_team_t<render_tree_t> team(num_workers, &tree);
	joblet_pool_t<bench_joblet_t> pool(num_workers, k_working_set_per_thread);
	bench_accumulator_t accumulator;

	// Bind each second context to the same subtree index as the worker's team context.
	std::vector<render_context_t> render_contexts(num_workers);
	if (has_render_context)
	{
		for (uint32_t thread_index = 0; thread_index < num_workers; ++thread_index)
			render_contexts[thread_index].initialize(tree, thread_index);
	}

	const auto render_context_of = [&](uint32_t thread_index) -> render_context_t&
	{
		return has_render_context ? render_contexts[thread_index] : team.context(thread_index);
	};

	// Contiguous array so one address-range test distinguishes render joblets from phase work.
	std::vector<render_joblet_t> render_joblets(std::max<size_t>(size_t(num_workers) * num_render_per_worker, 1));
	const uintptr_t render_begin = reinterpret_cast<uintptr_t>(render_joblets.data());
	const uintptr_t render_num_bytes = num_render_per_worker == 0 ? 0 : uintptr_t(render_joblets.size() * sizeof(render_joblet_t));

	std::vector<padded_random_state_t> random_states(num_workers);
	for (uint32_t thread_index = 0; thread_index < num_workers; ++thread_index)
		random_states[thread_index].value = 0x9e3779b9u + (thread_index * 0x85ebca6bu);

	team.run([&](uint32_t thread_index)
		{
			render_context_t& context = team.context(thread_index);

			bench_joblet_t* joblets = pool.thread_slice(thread_index);
			uint32_t& random_state = random_states[thread_index].value;

			for (uint32_t index = 0; index < k_working_set_per_thread; ++index)
				tree.add(context, joblets[index], draw_phase_priority(mix, random_state));

			for (uint32_t index = 0; index < num_render_per_worker; ++index)
			{
				render_joblet_t& render = render_joblets[(thread_index * num_render_per_worker) + index];
				tree.add(render_context_of(thread_index), render, k_render_priority);
			}
		});

	check_fast_path(state, team);

	std::atomic<bool> starved{false};
	std::vector<latency_histogram_t> histograms(num_workers);
	std::vector<render_counts_t> counts(num_workers);
	uint64_t previous_total_ops = 0;

	for (auto _ : state)
	{
		// Timestamp before workers start so samples from prior windows are filtered out.
		const int64_t window_start_ns = now_ns();

		const double seconds = team.run([&](uint32_t thread_index)
			{
				render_context_t& context = team.context(thread_index);

				const uint64_t num_ops = run_render_window(context, render_context_of(thread_index), team, mix, share_period, render_begin, render_num_bytes,
					window_start_ns, random_states[thread_index].value, histograms[thread_index], counts[thread_index]);

				if (num_ops == k_starved) [[unlikely]]
					starved.store(true, std::memory_order_relaxed);
			});

		uint64_t total_ops = 0;
		for (uint32_t thread_index = 0; thread_index < num_workers; ++thread_index)
			total_ops += counts[thread_index].num_removals;

		state.SetIterationTime(seconds);
		accumulator.add(seconds, total_ops - previous_total_ops);
		previous_total_ops = total_ops;
	}

	if (starved.load(std::memory_order_relaxed))
		state.SkipWithError("A thread starved, even against the raised budget these rows carry");

	latency_histogram_t merged;
	render_counts_t total;

	for (uint32_t thread_index = 0; thread_index < num_workers; ++thread_index)
	{
		merged.merge(histograms[thread_index]);
		total.num_removals += counts[thread_index].num_removals;
		total.num_render += counts[thread_index].num_render;
		total.num_masked += counts[thread_index].num_masked;
		total.num_masked_misses += counts[thread_index].num_masked_misses;
		total.num_carried += counts[thread_index].num_carried;
		total.max_retries = std::max(total.max_retries, counts[thread_index].max_retries);
	}

	state.counters["p50_ns"] = merged.percentile(0.50) * k_render_bucket_ns;
	state.counters["p99_ns"] = merged.percentile(0.99) * k_render_bucket_ns;
	state.counters["max_ns"] = merged.max_ns() * k_render_bucket_ns;
	state.counters["samples"] = double(merged.count());
	state.counters["max_retries"] = double(total.max_retries);
	state.counters["render_share_pct"] = total.num_removals != 0 ? 100.0 * double(total.num_render) / double(total.num_removals) : 0.0;
	state.counters["masked_miss_pct"] = total.num_masked != 0 ? 100.0 * double(total.num_masked_misses) / double(total.num_masked) : 0.0;

	check_fast_path(state, team);

	// Flush each second context on its worker thread so free entries return before tree destruction.
	if (has_render_context)
		team.run([&](uint32_t thread_index) { render_contexts[thread_index].flush(); });

	drain_tree(state, team);

	report_barrier_parks(state, team);
	accumulator.report(state);
}

static void register_render_share_sweep(benchmark::internal::Benchmark* bench)
{
	const int64_t max_workers = int64_t(num_performance_cores());

	// Keep share >= 16 so per-render clock reads do not dominate throughput (see bm_priority_starved).
	for (int64_t num_workers : { int64_t(1), int64_t(4), max_workers })
	{
		if (num_workers > max_workers || (num_workers == 4 && max_workers <= 4))
			continue;

		for (int64_t num_render : { 0, 1, 4 })
		{
			for (int64_t share_period : { 0, 16, 64, 256 })
				bench->Args({ num_workers, share_period, num_render, 0 });
		}

		// Test the second context when multiple render joblets wait in each subtree.
		for (int64_t share_period : { 16, 64, 256 })
			bench->Args({ num_workers, share_period, 4, 1 });
	}

	bench->ArgNames({ "workers", "share", "render", "context" });
	bench->UseManualTime();
}

BENCHMARK(bm_priority_render_share)->Apply(register_render_share_sweep);
