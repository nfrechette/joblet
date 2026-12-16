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

#include "benchmark.impl.h"
#include "bench_android_topology.h"
#include "bench_windows_topology.h"

#include <joblet/joblet_tree.h>
#include <joblet/joblet_utils.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#if defined(_MSC_VER)
	#include <intrin.h>
#endif

#if defined(__APPLE__)
	#include <pthread.h>
	#include <sys/sysctl.h>
#elif defined(_WIN32)
	#define WIN32_LEAN_AND_MEAN
	#define NOMINMAX
	#include <windows.h>
#endif

namespace joblet_bench
{
	using namespace joblet;

	// Default 4-priority tree configuration shared by all benchmarks and comparison arms.
	// Build flags of the form -DJOBLET_BENCH_<SETTING>=... override individual settings.
	// Undefined macros leave the library default intact, with platform-specific defaults preserved.
	struct bench_settings_t : joblet_tree_settings_t
	{
#if defined(JOBLET_BENCH_FREE_ENTRY_RELEASE_CACHE)
		static constexpr bool k_free_entry_release_cache = JOBLET_BENCH_FREE_ENTRY_RELEASE_CACHE != 0;
#endif
#if defined(JOBLET_BENCH_FREE_ENTRY_CACHE_BY_POINTER)
		static constexpr bool k_free_entry_cache_by_pointer = JOBLET_BENCH_FREE_ENTRY_CACHE_BY_POINTER != 0;
#endif
#if defined(JOBLET_BENCH_DEFER_CACHED_LEAF_CLEAR)
		static constexpr bool k_defer_cached_leaf_clear = JOBLET_BENCH_DEFER_CACHED_LEAF_CLEAR != 0;
#endif
#if defined(JOBLET_BENCH_SPLIT_DRAIN)
		static constexpr bool k_split_drain = JOBLET_BENCH_SPLIT_DRAIN != 0;
#endif
#if defined(JOBLET_BENCH_RELAXED_PRIORITY_WALK)
		static constexpr bool k_relaxed_priority_walk = JOBLET_BENCH_RELAXED_PRIORITY_WALK != 0;
#endif
#if defined(JOBLET_BENCH_VALIDATE_CONTEXT)
		static constexpr bool k_validate_context = JOBLET_BENCH_VALIDATE_CONTEXT != 0;
#endif
#if defined(JOBLET_BENCH_BOOST_SPILLED_FIRST_PERIOD)
		static constexpr uint32_t k_boost_spilled_first_period = JOBLET_BENCH_BOOST_SPILLED_FIRST_PERIOD;
#endif
#if defined(JOBLET_BENCH_NUM_LEAF_NODES_PER_SUBTREE)
		static constexpr uint32_t k_num_leaf_nodes_per_subtree = JOBLET_BENCH_NUM_LEAF_NODES_PER_SUBTREE;
#endif
	};

	using tree_t = joblet_tree_t<4, bench_settings_t>;
	using thread_context_t = tree_t::thread_context_t;
	using boost_context_t = tree_t::boost_context_t;
	using tree_stats_t = tree_t::tree_stats_t;

	// Single-subtree variant (no root level) for bm_topology_ and bm_mpsc; inherits all other settings.
	struct bench_single_subtree_settings_t : bench_settings_t
	{
		static constexpr joblet_tree_topology_t k_topology = joblet_tree_topology_t::single_subtree;
	};

	using single_tree_t = joblet_tree_t<4, bench_single_subtree_settings_t>;

	// Multi-domain variant (domains between subtrees and root) for bm_domain_ and bm_topology_.
	struct bench_multi_domain_settings_t : bench_settings_t
	{
		static constexpr joblet_tree_topology_t k_topology = joblet_tree_topology_t::multi_domain;
	};

	using multi_tree_t = joblet_tree_t<4, bench_multi_domain_settings_t>;

	static constexpr uint32_t k_num_priorities = tree_t::k_num_priorities;

	// Capacity alias from tree_t so full-tree and fast-path rows stay aligned with the tree.
	static constexpr uint32_t k_num_joblets_per_subtree = tree_t::k_num_joblets_per_subtree;

	// Operations per timed batch. Batches amortize clock overhead and keep setup outside the clock.
	// Sized below one subtree capacity (4096) so fast-path rows never hit overflow paths.
	static constexpr uint32_t k_batch_size = 2048;

	using bench_clock_t = std::chrono::steady_clock;

	inline double elapsed_seconds(bench_clock_t::time_point start, bench_clock_t::time_point end)
	{
		return std::chrono::duration<double>(end - start).count();
	}

	// Steady clock as plain nanoseconds for cross-thread atomic handoff (std::atomic<time_point> is not portable).
	inline int64_t now_ns()
	{
		return std::chrono::duration_cast<std::chrono::nanoseconds>(bench_clock_t::now().time_since_epoch()).count();
	}

	//////////////////////////////////////////////////////////////////////////
	// Measured window
	//
	// Multi-threaded rows run for a fixed wall-clock window rather than a fixed op count.
	// Under a fixed op count, early finishers spin on the barrier and steal cores from late workers.
	// A shared window ends for all threads at once and makes thread_cv meaningful.

	static constexpr std::chrono::milliseconds k_window{ 200 };

	// Check the clock every 256 ops because steady_clock costs more than one tree operation.
	static constexpr uint32_t k_ops_per_deadline_check = 256;

	// Generous retry cap for best-effort try_remove against a resident set so starvation fails instead of hangs.
	static constexpr uint32_t k_max_starvation_attempts = 4096;

	// Sentinel returned by worker loops when k_max_starvation_attempts expires.
	static constexpr uint64_t k_starved = ~uint64_t(0);

	//////////////////////////////////////////////////////////////////////////
	// Platform helpers

	// macOS lacks pthread_setaffinity_np, so request user-interactive QoS to bias toward P-cores.
	// This is a scheduler hint rather than a hard pin, so macOS runs carry higher variance.
	inline void set_bench_thread_qos()
	{
#if defined(__APPLE__)
		pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
	}

	// Pins a worker to one logical processor on Windows (SetThreadAffinityMask) or Android (fastest cores first).
	// Falls back to QoS hints on macOS. See bench_windows_topology.h and bench_android_topology.h.
	inline void pin_bench_thread(uint32_t thread_index)
	{
#if defined(_WIN32)
		const std::vector<uint32_t>& order = windows_pin_order();
		if (!order.empty())
		{
			const uint32_t logical_processor = order[thread_index % static_cast<uint32_t>(order.size())];
			SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR(1) << logical_processor);
		}
#elif defined(__ANDROID__)
		android_pin_calling_thread(android_pinned_cpu(thread_index));
#else
		set_bench_thread_qos();
		(void)thread_index;
#endif
	}

	// Architecture spin hint that throttles the pipeline and yields SMT issue slots.
	// Prefer this over std::this_thread::yield in spin waits; see spin_backoff_t.
	inline void cpu_relax()
	{
#if defined(_MSC_VER)
	#if defined(_M_ARM64)
		__yield();
	#else
		_mm_pause();
	#endif
#elif defined(__x86_64__) || defined(__i386__)
		__builtin_ia32_pause();
#elif defined(__aarch64__) || defined(__arm__)
		__asm__ __volatile__("yield");
#endif
	}

	// Bounded spin wait that escalates to a mutex park after k_spin_budget.
	// Avoids std::this_thread::yield: on Windows, MSVC maps it to SwitchToThread on the caller's
	// pinned logical processor, which spins at 100% CPU in kernel calls without a real yield.
	//
	// Uses a wall-clock budget (250us) rather than an iteration count because pause latency varies
	// widely across Apple Silicon and x86. The budget exceeds a normal round handoff (tens of us)
	// so workers do not park mid-measurement, yet stays well below untimed inter-round gaps.
	class spin_backoff_t
	{
	public:
		// Executes one cpu_relax and returns true once the spin budget expires.
		// One pause per call lets the caller re-test its condition every iteration.
		bool pause()
		{
			cpu_relax();

			// Read the clock once per batch because steady_clock costs more than cpu_relax.
			if (++m_count < k_pauses_per_clock_check)
				return false;

			m_count = 0;

			const bench_clock_t::time_point now = bench_clock_t::now();

			if (!m_started)
			{
				m_started = true;
				m_deadline = now + k_spin_budget;
				return false;
			}

			return now >= m_deadline;
		}

		void reset()
		{
			m_count = 0;
			m_started = false;
		}

	private:
		static constexpr std::chrono::microseconds k_spin_budget{ 250 };
		static constexpr uint32_t k_pauses_per_clock_check = 256;

		bench_clock_t::time_point m_deadline;
		uint32_t m_count = 0;
		bool m_started = false;
	};

	// Caps default thread sweeps to performance cores so efficiency cores do not bend the curve.
	// Android returns all cores because little cores are half the SoC and pin order places them last;
	// see bench_android_topology.h.
	inline uint32_t num_performance_cores()
	{
#if defined(__APPLE__)
		uint32_t num_cores = 0;
		size_t num_cores_size = sizeof(num_cores);
		if (sysctlbyname("hw.perflevel0.logicalcpu", &num_cores, &num_cores_size, nullptr, 0) == 0 && num_cores != 0)
			return num_cores;
#endif

		const uint32_t num_hardware_threads = std::thread::hardware_concurrency();
		return num_hardware_threads != 0 ? num_hardware_threads : 4;
	}

	// Resident joblets per thread for the aliased sweep.
	// A leaf holds 64 entries: below 64, a thread stays inside its own leaf and avoids cross-thread
	// carry; at 64 or more, carry occurs and contention varies non-monotonically across resident sizes.
	// 48 sits below the boundary, 64 sits on it, and 256 sits well above it without overflow.
	// See docs/details/free_entry_cache.md.
	static constexpr int64_t k_aliased_working_sets[] = { 48, 64, 256 };

	// Shared registration for bm_scaling_aliased and bm_tbb_q_scaling_aliased so both arms sweep
	// the same structure counts and resident sizes. structure_arg_name stays per-arm ("subtrees" or
	// "queues") because report.py pivots on it.
	inline void register_aliasing_sweep(benchmark::internal::Benchmark* bench, const char* structure_arg_name)
	{
		const int64_t num_threads = int64_t(num_performance_cores());

		// Sweep from one structure per thread down to one shared structure.
		for (int64_t num_structures : { num_threads, num_threads / 2, num_threads / 4, int64_t(1) })
		{
			if (num_structures < 1)
				continue;

			for (int64_t working_set : k_aliased_working_sets)
				bench->Args({ num_structures, 0, working_set });
		}

		bench->ArgNames({ structure_arg_name, "weight", "resident" });
		bench->UseManualTime();
	}

	//////////////////////////////////////////////////////////////////////////
	// Contended overflow workload
	//
	// Shared by bm_add_evict_contended (bench_full_tree.cpp) and bm_counters_add_overflow
	// (bench_counters.cpp) so counter rows match timed rows on the identical workload.

	// Large batch per thread so setup and OS jitter do not dominate the timed window.
	static constexpr uint32_t k_contended_batch_size = 2048;

	// Shorter minimum time because full-tree setup takes much longer than the timed batch.
	static constexpr double k_contended_min_time = 0.1;

	// Overflow arm selector for contended add rows.
	enum class evict_outcome_t : int64_t
	{
		// Each worker's own subtree is full of lower-priority work it can displace.
		evict = 0,

		// Each worker's own subtree holds only higher-priority work; displaceable work sits in unowned subtrees.
		spill = 1,
	};

	// Tree prefill and add priorities for one contended overflow arm.
	struct contended_overflow_layout_t
	{
		uint32_t num_unowned_subtrees;
		joblet_priority_t resident_priority;
		joblet_priority_t added_priority;
	};

	inline contended_overflow_layout_t make_contended_overflow_layout(uint32_t num_threads, evict_outcome_t outcome)
	{
		const bool wants_spill = outcome == evict_outcome_t::spill;

		// The spill arm puts displaceable work in unowned subtrees past worker indices 0..num_threads-1.
		// Reserve one subtree more than the batch can consume so cross-subtree eviction never runs dry.
		const uint32_t num_unowned_subtrees = wants_spill
			? (align_to(num_threads * k_contended_batch_size, k_num_joblets_per_subtree) / k_num_joblets_per_subtree) + 1
			: 0;

		// Fill at high and add at normal so the spill arm pays the failed eviction scan at low;
		// an add at low priority would skip the eviction loop.
		const joblet_priority_t resident_priority = wants_spill ? joblet_priority_t::high : joblet_priority_t::low;
		const joblet_priority_t added_priority = wants_spill ? joblet_priority_t::normal : joblet_priority_t::high;

		return { num_unowned_subtrees, resident_priority, added_priority };
	}

	// Sweeps both outcomes across 1..num_performance_cores(), outcome outermost so report.py groups each arm.
	inline void register_contended_sweep(benchmark::internal::Benchmark* bench)
	{
		const int64_t max_threads = int64_t(num_performance_cores());

		for (int64_t outcome = int64_t(evict_outcome_t::evict); outcome <= int64_t(evict_outcome_t::spill); ++outcome)
		{
			for (int64_t num_threads = 1; num_threads <= max_threads; ++num_threads)
				bench->Args({ num_threads, outcome });
		}

		bench->ArgNames({ "threads", "outcome" });
		bench->UseManualTime();
		bench->MinTime(k_contended_min_time);
	}

	//////////////////////////////////////////////////////////////////////////
	// Joblet storage

	// Benchmark joblet derived from joblet_t with an empty indirect dispatch thunk.
	// The function pointer matches Work Contracts' indirect dispatch and keeps payload cost separate.
	// k_joblet_size selects either cache-line isolation (bench_joblet_t) or compact storage (compact_joblet_t).
	template<size_t k_joblet_size>
	struct alignas(k_joblet_size) padded_joblet_t : joblet_t
	{
		using dispatch_t = void (*)(padded_joblet_t*);

		padded_joblet_t()
			: dispatch_fun(&padded_joblet_t::dispatch_thunk)
		{
		}

		void dispatch() { dispatch_fun(this); }

		static void dispatch_thunk(padded_joblet_t*)
		{
		}

		dispatch_t dispatch_fun = nullptr;
	};

	// Minimum joblet size: joblet_t header plus one dispatch function pointer.
	static constexpr size_t k_compact_joblet_size = sizeof(joblet_t) + sizeof(void*);

	// Cache-line-padded joblet for multi-threaded rows where a joblet can move across cores.
	// Matches a real job descriptor size and prevents false cache-line contention in the caller's pool.
	// Uses k_false_sharing_size (consistent with the library; measured within 0.0% median of 128 bytes).
	using bench_joblet_t = padded_joblet_t<k_false_sharing_size>;

	// Unpadded joblet for single-threaded rows where no second thread touches the pool.
	// Avoids 16x footprint bloat when cross-core contention cannot occur.
	using compact_joblet_t = padded_joblet_t<k_compact_joblet_size>;

	static_assert(sizeof(bench_joblet_t) == k_false_sharing_size, "bench_joblet_t should be exactly one line");
	static_assert(sizeof(compact_joblet_t) == k_compact_joblet_size, "compact_joblet_t should carry no padding");

	// Downcasts a removed joblet_t pointer to the benchmark's concrete joblet type.
	template<typename joblet_type_t>
	inline joblet_type_t* to_bench_joblet(joblet_t* joblet)
	{
		return static_cast<joblet_type_t*>(joblet);
	}

	//////////////////////////////////////////////////////////////////////////
	// Priority workload
	//
	// Shared by bench_priority.cpp, bench_counters.cpp, and the oneTBB priority arms so every arm
	// draws from the identical priority table and times probes the same way.

	// Priority lookup table of 16 slots so uniform, mixed, and spread rows run the identical hot loop.
	static constexpr uint32_t k_mix_period = 16;

	struct priority_mix_t
	{
		joblet_priority_t slots[k_mix_period];
	};

	// Indexed by the mix argument:
	//   0 uniform: all normal (control; only one priority mask is active).
	//   1 mixed: realistic frame mix (1 realtime, 2 high, 8 normal, 5 low).
	//   2 spread: equal quarters across all four priorities (worst case for mask contention).
	static constexpr priority_mix_t k_priority_mixes[] =
	{
		{{
			joblet_priority_t::normal, joblet_priority_t::normal, joblet_priority_t::normal, joblet_priority_t::normal,
			joblet_priority_t::normal, joblet_priority_t::normal, joblet_priority_t::normal, joblet_priority_t::normal,
			joblet_priority_t::normal, joblet_priority_t::normal, joblet_priority_t::normal, joblet_priority_t::normal,
			joblet_priority_t::normal, joblet_priority_t::normal, joblet_priority_t::normal, joblet_priority_t::normal,
		}},
		{{
			joblet_priority_t::realtime,
			joblet_priority_t::high, joblet_priority_t::high,
			joblet_priority_t::normal, joblet_priority_t::normal, joblet_priority_t::normal, joblet_priority_t::normal,
			joblet_priority_t::normal, joblet_priority_t::normal, joblet_priority_t::normal, joblet_priority_t::normal,
			joblet_priority_t::low, joblet_priority_t::low, joblet_priority_t::low, joblet_priority_t::low,
			joblet_priority_t::low,
		}},
		{{
			joblet_priority_t::realtime, joblet_priority_t::realtime, joblet_priority_t::realtime, joblet_priority_t::realtime,
			joblet_priority_t::high, joblet_priority_t::high, joblet_priority_t::high, joblet_priority_t::high,
			joblet_priority_t::normal, joblet_priority_t::normal, joblet_priority_t::normal, joblet_priority_t::normal,
			joblet_priority_t::low, joblet_priority_t::low, joblet_priority_t::low, joblet_priority_t::low,
		}},
	};

	static constexpr uint32_t k_num_priority_mixes = uint32_t(sizeof(k_priority_mixes) / sizeof(k_priority_mixes[0]));

	// Higher starvation budget (16x default) for mixed-priority rows, which can exceed 4096 consecutive
	// misses at high thread counts. Shared with bench_counters.cpp so both arms use the same cap.
	static constexpr uint32_t k_mixed_starvation_attempts = 64 * 1024;

	// Cheap register-only xorshift32 generator so every priority mix row pays identical draw overhead.
	inline uint32_t next_random(uint32_t& state)
	{
		state ^= state << 13;
		state ^= state >> 17;
		state ^= state << 5;
		return state;
	}

	// Cache-line-padded per-thread RNG state because every operation updates it.
	struct alignas(k_false_sharing_size) padded_random_state_t
	{
		uint32_t value = 0;
	};

	inline joblet_priority_t draw_priority(const priority_mix_t& mix, uint32_t& random_state)
	{
		return mix.slots[next_random(random_state) % k_mix_period];
	}

	// Latency probe joblet whose dispatch thunk records now_ns() when a worker runs it.
	// Isolated on its own cache line so background joblets do not contend on the handoff word.
	struct alignas(k_false_sharing_size) probe_joblet_t : bench_joblet_t
	{
		probe_joblet_t()
		{
			dispatch_fun = &probe_joblet_t::stamp;
		}

		static void stamp(bench_joblet_t* joblet)
		{
			probe_joblet_t& probe = *static_cast<probe_joblet_t*>(joblet);
			probe.dispatched_ns.store(now_ns(), std::memory_order_release);
		}

		// Zero means in flight; cleared before each add, published with release in stamp(), read with acquire.
		std::atomic<int64_t> dispatched_ns{ 0 };
	};

	// Margin before window close when the prober stops so in-flight probes still have live workers.
	static constexpr std::chrono::milliseconds k_probe_guard{ 5 };

	// Check the clock once every 256 spins while the prober waits on the atomic timestamp.
	static constexpr uint32_t k_probe_clock_mask = 255;

	// Contiguous per-thread joblet slices, each aligned to k_false_sharing_size.
	// Separates compact_joblet_t slices across cache lines and gives bench_joblet_t contiguous ownership.
	// Templated on joblet_type_t so rows can store custom derived joblets.
	template<typename joblet_type_t>
	class joblet_pool_t
	{
	public:
		// Clamp stride to at least 1 when sizeof(joblet_type_t) >= k_false_sharing_size.
		static constexpr uint32_t k_joblets_per_cache_line =
			uint32_t(k_false_sharing_size >= sizeof(joblet_type_t) ? k_false_sharing_size / sizeof(joblet_type_t) : 1);

		joblet_pool_t(uint32_t num_threads, uint32_t num_joblets_per_thread)
			: m_num_joblets_per_thread(align_to(num_joblets_per_thread, k_joblets_per_cache_line))
		{
			// Allocate one extra line so alignment stays inside the array bounds.
			const uint32_t num_joblets = (num_threads * m_num_joblets_per_thread) + k_joblets_per_cache_line;

			m_storage.reset(new joblet_type_t[num_joblets]);
			m_joblets = align_to(m_storage.get(), k_false_sharing_size);
		}

		// Returns the aligned slice of num_joblets_per_thread entries for thread_index.
		joblet_type_t* thread_slice(uint32_t thread_index) const
		{
			return m_joblets + (thread_index * m_num_joblets_per_thread);
		}

		uint32_t joblets_per_thread() const { return m_num_joblets_per_thread; }

	private:
		std::unique_ptr<joblet_type_t[]> m_storage;
		joblet_type_t* m_joblets = nullptr;
		uint32_t m_num_joblets_per_thread = 0;
	};

	//////////////////////////////////////////////////////////////////////////
	// Worker team

	// Cache-line-padded per-worker end timestamp so concurrent writes at round exit do not contend.
	struct alignas(k_false_sharing_size) padded_time_point_t
	{
		bench_clock_t::time_point value;
	};

	// Defined below beside the payload implementations that read the per-thread cursor.
	inline void seed_payload_cursor(uint32_t thread_index);

	// Persistent worker pool spawned once and reused across iterations to keep thread creation out
	// of timed windows. Each worker owns a registered tree context bound explicitly to subtree
	// thread_index so per-thread metrics map deterministically to subtrees.
	//
	// Comparison rows pass tree = nullptr and leave contexts uninitialized (which the library refuses
	// if called by mistake). Templated on tree_type to support single_tree_t and multi_tree_t.
	template<class tree_type>
	class basic_worker_team_t
	{
	public:
		using context_type = typename tree_type::thread_context_t;

		explicit basic_worker_team_t(uint32_t num_threads, tree_type* tree = nullptr)
			: m_contexts(num_threads)
			, m_end_times(num_threads)
			, m_tree(tree)
			, m_num_threads(num_threads)
		{
			if (m_tree != nullptr)
			{
				for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
					m_contexts[thread_index].initialize(*m_tree, thread_index);
			}

			m_workers.reserve(num_threads);

			for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
				m_workers.emplace_back([this, thread_index]() { worker_main(thread_index); });

			wait_for_workers();
		}

		~basic_worker_team_t()
		{
			m_shutdown.store(true, std::memory_order_relaxed);
			release_round();

			for (std::thread& worker : m_workers)
				worker.join();
		}

		basic_worker_team_t(const basic_worker_team_t&) = delete;
		basic_worker_team_t& operator=(const basic_worker_team_t&) = delete;

		// Runs fn(thread_index) once on every worker and returns wall time from release to the last exit.
		// Includes barrier wake-up skew so slow wake-ups appear in the measured window.
		double run(const std::function<void(uint32_t)>& fn)
		{
			m_fn = &fn;
			m_num_done.store(0, std::memory_order_relaxed);
			m_round_complete.store(false, std::memory_order_relaxed);

			const bench_clock_t::time_point start = bench_clock_t::now();
			m_deadline = start + k_window;
			release_round();

			wait_for_workers();

			bench_clock_t::time_point end = m_end_times[0].value;
			for (uint32_t thread_index = 1; thread_index < m_num_threads; ++thread_index)
				end = std::max(end, m_end_times[thread_index].value);

			return elapsed_seconds(start, end);
		}

		// Shared stop instant for duration-based rows, fixed before release so all workers stop together.
		// Per-thread deadlines would stagger exits and let early finishers steal cores while on the barrier.
		bench_clock_t::time_point deadline() const { return m_deadline; }

		uint32_t size() const { return m_num_threads; }

		// Returns the worker's registered tree context (omitted from fn's signature for treeless comparison rows).
		context_type& context(uint32_t thread_index) { return m_contexts[thread_index]; }

		// Returns the associated tree, or nullptr for comparison rows with no tree.
		tree_type* tree() const { return m_tree; }

		// Tree stats read by the last worker out of the previous round.
		// Google Benchmark's unpinned main thread must not call get_stats(), because it would pull all
		// leaf cache lines to a random CCX or die and make subsequent timed windows bimodal.
		typename tree_type::tree_stats_t last_round_stats() const { return m_last_round_stats; }

		// Total times a worker exhausted its spin budget and parked on the condition variable.
		// Zero means no timed window paid a thread wake-up; see docs/benchmark_m1_max.md and docs/benchmark_zen_plus.md.
		uint64_t num_blocking_waits() const { return m_num_blocking_waits.load(std::memory_order_relaxed); }

	private:
		// Hold m_mutex across the m_round store to prevent a lost wake-up before m_round_changed.wait.
		// Drop the lock before notify_all so woken workers do not block on m_mutex.
		void release_round()
		{
			{
				std::lock_guard<std::mutex> lock(m_mutex);
				m_round.fetch_add(1, std::memory_order_release);
			}

			m_round_changed.notify_all();
		}

		// Last worker out reads tree stats and signals completion to the main thread.
		void signal_done()
		{
			// acq_rel ensures the last worker sees all tree writes from other workers before get_stats().
			const uint32_t num_done = m_num_done.fetch_add(1, std::memory_order_acq_rel) + 1;
			if (num_done != m_num_threads)
				return;

			if (m_tree != nullptr)
				m_last_round_stats = m_tree->get_stats();

			// Release publishes m_last_round_stats to wait_for_workers() before notify_one.
			m_round_complete.store(true, std::memory_order_release);

			// Lock m_mutex to close the lost wake-up window; only one waiter exists so notify under lock.
			std::lock_guard<std::mutex> lock(m_mutex);
			m_all_done.notify_one();
		}

		// The main thread parks instead of a spin wait so it does not compete for cores against pinned workers.
		void wait_for_workers()
		{
			std::unique_lock<std::mutex> lock(m_mutex);
			m_all_done.wait(lock, [this]()
				{
					return m_round_complete.load(std::memory_order_acquire);
				});
		}

		void worker_main(uint32_t thread_index)
		{
			pin_bench_thread(thread_index);
			seed_payload_cursor(thread_index);

			uint32_t last_round = 0;

			// Signal initial readiness so the constructor can return.
			signal_done();

			while (true)
			{
				last_round = wait_for_round(last_round);

				if (m_shutdown.load(std::memory_order_relaxed))
					break;

				// Copy the callable onto the worker stack before any benchmark clock starts so capture reads
				// do not pull the main thread's stack cache line inside short timed windows.
				const std::function<void(uint32_t)> round_fn = *m_fn;

				round_fn(thread_index);

				m_end_times[thread_index].value = bench_clock_t::now();
				signal_done();
			}
		}

		// Spins for up to spin_backoff_t's budget so normal round handoffs stay in user space,
		// then parks on m_round_changed during long untimed gaps.
		uint32_t wait_for_round(uint32_t last_round)
		{
			spin_backoff_t backoff;

			uint32_t round = m_round.load(std::memory_order_acquire);
			while (round == last_round)
			{
				if (backoff.pause())
				{
					m_num_blocking_waits.fetch_add(1, std::memory_order_relaxed);

					std::unique_lock<std::mutex> lock(m_mutex);
					m_round_changed.wait(lock, [this, last_round]()
						{
							return m_round.load(std::memory_order_acquire) != last_round;
						});

					return m_round.load(std::memory_order_acquire);
				}

				round = m_round.load(std::memory_order_acquire);
			}

			return round;
		}

		std::vector<std::thread> m_workers;

		// One context per worker; the context type itself is cache-line aligned.
		std::vector<context_type> m_contexts;

		std::vector<padded_time_point_t> m_end_times;

		tree_type* m_tree = nullptr;

		// Published to workers by the release store on m_round.
		const std::function<void(uint32_t)>* m_fn = nullptr;
		bench_clock_t::time_point m_deadline;

		std::atomic<uint32_t> m_round{0};
		std::atomic<uint32_t> m_num_done{0};
		std::atomic<bool> m_shutdown{false};

		// Written by the last worker out; published by the release store on m_round_complete.
		std::atomic<bool> m_round_complete{false};
		typename tree_type::tree_stats_t m_last_round_stats;

		// Used only off the spin path: workers park during long gaps, and the main thread waits here.
		std::mutex m_mutex;
		std::condition_variable m_round_changed;
		std::condition_variable m_all_done;

		std::atomic<uint64_t> m_num_blocking_waits{0};

		uint32_t m_num_threads = 0;
	};

	using worker_team_t = basic_worker_team_t<tree_t>;

	//////////////////////////////////////////////////////////////////////////
	// Domains

	// Domain layout policy for multi-domain trees.
	enum class domain_layout_kind_t : uint32_t
	{
		one_domain,		// all subtrees in one domain (one bit set in top masks)
		ccx,			// one domain per L3 cache (one domain per CCX on Zen+)
		per_thread,		// one domain per subtree (one top bit per subtree)
	};

	// Maps workers to consecutive subtrees per L3 domain because pin order interleaves CCX siblings
	// past one thread per physical core. All three layout kinds share this thread-to-subtree order
	// so arms differ only in domain boundaries.
	struct domain_layout_t
	{
		std::vector<uint32_t> subtree_of_thread;
		std::vector<uint32_t> domain_sizes;
	};

	// Returns the L3 cache index for the processor assigned to thread_index (0 off Windows).
	inline uint32_t bench_thread_l3_index(uint32_t thread_index)
	{
#if defined(_WIN32)
		const std::vector<uint32_t>& order = windows_pin_order();
		const std::vector<uint64_t>& l3_masks = windows_l3_cache_masks();
		if (order.empty())
			return 0;

		const uint32_t logical_processor = order[thread_index % static_cast<uint32_t>(order.size())];
		for (uint32_t l3_index = 0; l3_index < static_cast<uint32_t>(l3_masks.size()); ++l3_index)
		{
			if (((l3_masks[l3_index] >> logical_processor) & 1) != 0)
				return l3_index;
		}
#else
		(void)thread_index;
#endif
		return 0;
	}

	inline domain_layout_t make_domain_layout(uint32_t num_threads, domain_layout_kind_t kind)
	{
		std::vector<uint32_t> threads_by_l3(num_threads);
		for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
			threads_by_l3[thread_index] = thread_index;

		std::stable_sort(threads_by_l3.begin(), threads_by_l3.end(),
			[](uint32_t lhs, uint32_t rhs) { return bench_thread_l3_index(lhs) < bench_thread_l3_index(rhs); });

		domain_layout_t layout;
		layout.subtree_of_thread.resize(num_threads);

		for (uint32_t subtree_index = 0; subtree_index < num_threads; ++subtree_index)
		{
			const uint32_t thread_index = threads_by_l3[subtree_index];
			layout.subtree_of_thread[thread_index] = subtree_index;

			if (kind == domain_layout_kind_t::per_thread)
				layout.domain_sizes.push_back(1);
			else if (kind == domain_layout_kind_t::one_domain)
			{
				if (layout.domain_sizes.empty())
					layout.domain_sizes.push_back(0);
				layout.domain_sizes.back() += 1;
			}
			else
			{
				const bool starts_domain = subtree_index == 0
					|| bench_thread_l3_index(thread_index) != bench_thread_l3_index(threads_by_l3[subtree_index - 1]);
				if (starts_domain)
					layout.domain_sizes.push_back(0);
				layout.domain_sizes.back() += 1;
			}
		}

		return layout;
	}

	// Builds a tree of num_subtrees subtrees with layout domains when tree_type is multi-domain.
	// Returns by value (guaranteed copy elision for non-movable trees).
	template<class tree_type>
	inline tree_type make_bench_tree(uint32_t num_subtrees, const domain_layout_t* layout)
	{
		if constexpr (joblet::joblet_impl::k_is_multi_domain<typename tree_type::settings_type>)
		{
			if (layout != nullptr)
				return tree_type(layout->domain_sizes.data(), uint32_t(layout->domain_sizes.size()));
		}

		(void)layout;
		return tree_type(num_subtrees);
	}

	// Rebinds worker contexts to the subtrees assigned by layout (no-op when layout is nullptr).
	template<class tree_type>
	inline void apply_domain_layout(basic_worker_team_t<tree_type>& team, tree_type& tree, const domain_layout_t* layout)
	{
		if (layout == nullptr)
			return;

		for (uint32_t thread_index = 0; thread_index < team.size(); ++thread_index)
			team.context(thread_index).initialize(tree, layout->subtree_of_thread[thread_index]);
	}

	//////////////////////////////////////////////////////////////////////////
	// Reporting

	// Accumulates timed batches to report per-op mean and minimum beside throughput.
	struct bench_accumulator_t
	{
		double total_seconds = 0.0;
		uint64_t total_ops = 0;
		double best_ns_per_op = std::numeric_limits<double>::max();

		void add(double seconds, uint64_t num_ops)
		{
			total_seconds += seconds;
			total_ops += num_ops;

			if (num_ops != 0)
				best_ns_per_op = std::min(best_ns_per_op, (seconds * 1.0e9) / double(num_ops));
		}

		void report(benchmark::State& state) const
		{
			state.SetItemsProcessed(int64_t(total_ops));
			state.counters["ns_per_op"] = total_ops != 0 ? (total_seconds * 1.0e9) / double(total_ops) : 0.0;

			// Minimum batch time; prefer this over ns_per_op on single-threaded warm loops where slow
			// batches reflect external OS interference rather than code cost.
			state.counters["best_ns_per_op"] = total_ops != 0 ? best_ns_per_op : 0.0;
		}
	};

	// Standard deviation divided by mean, to match Work Contracts' per-task and per-thread fairness metric.
	inline double coefficient_of_variation(const uint64_t* values, uint32_t num_values)
	{
		if (num_values == 0)
			return 0.0;

		double total = 0.0;
		for (uint32_t index = 0; index < num_values; ++index)
			total += double(values[index]);

		const double mean = total / double(num_values);
		if (mean == 0.0)
			return 0.0;

		double variance = 0.0;
		for (uint32_t index = 0; index < num_values; ++index)
		{
			const double difference = double(values[index]) - mean;
			variance += difference * difference;
		}

		variance /= double(num_values);

		return std::sqrt(variance) / mean;
	}

	//////////////////////////////////////////////////////////////////////////
	// Latency

	// Operations averaged per latency sample.
	// On macOS, steady_clock has a 41.67ns tick and ~15.7ns read cost, so single ~23ns ops cannot
	// be timed directly. Each sample averages 64 ops (~1.5us, ~35 ticks) so real stalls remain visible
	// while bucket counts stay bounded in memory. Read p99 here as the worst 1% of 64-op runs.
	static constexpr uint32_t k_latency_batch_size = 64;

	class alignas(k_false_sharing_size) latency_histogram_t
	{
	public:
		// 1ns per bucket up to 16us; samples at or above 16us land in the overflow bucket at index k_num_buckets.
		static constexpr uint32_t k_num_buckets = 16 * 1024;

		void add(double ns)
		{
			const uint32_t bucket = ns >= 0.0 && ns < double(k_num_buckets) ? uint32_t(ns) : k_num_buckets;

			m_buckets[bucket]++;
			m_count++;
			m_max_ns = std::max(m_max_ns, ns);
		}

		// Merges a per-thread histogram after the run; workers record privately to avoid cache-line contention.
		void merge(const latency_histogram_t& other)
		{
			for (uint32_t index = 0; index <= k_num_buckets; ++index)
				m_buckets[index] += other.m_buckets[index];

			m_count += other.m_count;
			m_max_ns = std::max(m_max_ns, other.m_max_ns);
		}

		// Returns the smallest bucket at or below the given fraction, or m_max_ns if the tail overflows.
		double percentile(double fraction) const
		{
			if (m_count == 0)
				return 0.0;

			const uint64_t target = uint64_t(fraction * double(m_count));
			uint64_t running = 0;

			for (uint32_t index = 0; index < k_num_buckets; ++index)
			{
				running += m_buckets[index];

				if (running > target)
					return double(index);
			}

			return m_max_ns;
		}

		uint64_t count() const { return m_count; }
		double max_ns() const { return m_max_ns; }

		void report(benchmark::State& state) const
		{
			state.counters["p50_ns"] = percentile(0.50);
			state.counters["p99_ns"] = percentile(0.99);
			state.counters["p999_ns"] = percentile(0.999);
			state.counters["max_ns"] = m_max_ns;
			state.counters["samples"] = double(m_count);
		}

	private:
		// Index k_num_buckets is the overflow bucket.
		uint32_t m_buckets[k_num_buckets + 1] = {};

		uint64_t m_count = 0;
		double m_max_ns = 0.0;
	};

	//////////////////////////////////////////////////////////////////////////
	// Job payloads
	//
	// Scheduler overhead depends on the payload because out-of-order execution overlaps adjacent jobs
	// differently based on what stays in flight; see docs/details/descent_and_tail_calls.md.
	// The payload kind rides in the top byte of weight so payload rows reuse the single weight argument.
	enum class payload_kind_t : uint32_t
	{
		stack,			// multiply chain through DoNotOptimize's stack slot (store-to-load forward per step)
		reg,			// same multiply chain held in a register
		ilp,			// eight independent ALU chains (issue-width bound)
		fp,				// double-precision multiply-add chain
		branch,			// data-dependent branch on random bits (50% mispredict rate)
		hash,			// L1-resident linear-probe table lookups (50% hit rate)
		chase_64k,		// pointer chase across 64KB, one 128-byte line per hop
		chase_4m,		// pointer chase across 4MB, one 128-byte line per hop
		chase_256m,		// pointer chase across 256MB, one 128-byte line per hop
		stream_64m,		// sequential sum across 64MB, one 128-byte line per step
	};

	static constexpr uint32_t k_num_payload_kinds = 10;
	static constexpr uint32_t k_payload_kind_shift = 24;
	static constexpr uint32_t k_payload_weight_mask = (1u << k_payload_kind_shift) - 1;

	// Iteration counts tuned to ~100ns (short) and ~1us (long) inline on M1.
	// Compare scheduler rows against bm_payload_inline on the target machine.
	struct payload_kind_desc_t
	{
		const char* name;
		uint32_t short_iterations;
		uint32_t long_iterations;
	};

	static constexpr payload_kind_desc_t k_payload_kinds[k_num_payload_kinds] =
	{
		{ "stack",		49,		491 },
		{ "reg",		110,	1110 },
		{ "ilp",		53,		534 },
		{ "fp",			108,	857 },
		{ "branch",		30,		296 },
		{ "hash",		32,		317 },
		{ "chase_64k",	89,		889 },
		{ "chase_4m",	18,		181 },
		{ "chase_256m",	1,		10 },
		{ "stream_64m",	45,		453 },
	};

	inline uint32_t payload_weight(payload_kind_t kind, bool is_long)
	{
		const payload_kind_desc_t& desc = k_payload_kinds[uint32_t(kind)];
		return (uint32_t(kind) << k_payload_kind_shift) | (is_long ? desc.long_iterations : desc.short_iterations);
	}

	// Read-only buffers for memory payloads; initialized by payload_scope_t before workers start.
	struct payload_buffers_t
	{
		const uint32_t* chase = nullptr;	// one index per 128-byte line, single Hamiltonian cycle
		uint32_t num_chase_lines = 0;
		const uint64_t* stream = nullptr;
		uint64_t stream_mask = 0;			// word mask (buffer size is a power of two)
		const uint8_t* random_bytes = nullptr;
		const uint32_t* table = nullptr;
	};

	inline payload_buffers_t g_payload_buffers;

	// Per-thread position so consecutive calls visit fresh lines and continue streams.
	inline thread_local uint64_t t_payload_cursor = 0;

	// Seeds each worker cursor deterministically from thread_index so SMT siblings do not chase
	// the same cache lines in lockstep.
	inline void seed_payload_cursor(uint32_t thread_index)
	{
		// splitmix64 spreads adjacent indices across every buffer size.
		uint64_t value = uint64_t(thread_index) + 0x9E3779B97F4A7C15ULL;
		value = (value ^ (value >> 30)) * 0xBF58476D1CE4E5B9ULL;
		value = (value ^ (value >> 27)) * 0x94D049BB133111EBULL;

		// Align to 16 words (128 bytes) so stream_64m never reads across a line or past the buffer end.
		t_payload_cursor = (value ^ (value >> 31)) & ~uint64_t(15);
	}

	static constexpr uint32_t k_payload_random_bytes = 65536;
	static constexpr uint32_t k_payload_table_slots = 4096;

	// Allocates memory buffers for one payload row and frees them on exit (e.g. the 256MB chase buffer).
	class payload_scope_t
	{
	public:
		explicit payload_scope_t(payload_kind_t kind)
		{
			std::mt19937_64 random(12345);

			if (kind == payload_kind_t::chase_64k || kind == payload_kind_t::chase_4m || kind == payload_kind_t::chase_256m)
			{
				const uint64_t num_bytes = kind == payload_kind_t::chase_64k ? (64ULL << 10) : kind == payload_kind_t::chase_4m ? (4ULL << 20) : (256ULL << 20);
				const uint32_t num_lines = uint32_t(num_bytes / 128);

				// Sattolo's shuffle creates a single cycle through every line.
				std::vector<uint32_t> order(num_lines);
				for (uint32_t index = 0; index < num_lines; ++index)
					order[index] = index;
				for (uint32_t index = num_lines - 1; index > 0; --index)
					std::swap(order[index], order[random() % index]);

				m_words.assign(size_t(num_lines) * 32, 0);
				for (uint32_t index = 0; index < num_lines; ++index)
					m_words[size_t(order[index]) * 32] = order[(index + 1) % num_lines] * 32;

				g_payload_buffers.chase = m_words.data();
				g_payload_buffers.num_chase_lines = num_lines;
			}
			else if (kind == payload_kind_t::stream_64m)
			{
				m_stream.resize((64ULL << 20) / 8);
				for (size_t index = 0; index < m_stream.size(); ++index)
					m_stream[index] = index;

				g_payload_buffers.stream = m_stream.data();
				g_payload_buffers.stream_mask = m_stream.size() - 1;
			}
			else if (kind == payload_kind_t::branch)
			{
				m_bytes.resize(k_payload_random_bytes);
				for (uint8_t& byte : m_bytes)
					byte = uint8_t(random());

				g_payload_buffers.random_bytes = m_bytes.data();
			}
			else if (kind == payload_kind_t::hash)
			{
				// Half-full table with keys drawn from 1..k_payload_table_slots gives a 50% hit rate.
				m_words.assign(k_payload_table_slots, 0);
				for (uint32_t count = 0; count < k_payload_table_slots / 2;)
				{
					const uint32_t key = 1 + uint32_t(random() % k_payload_table_slots);
					uint32_t slot = (key * 0x9E3779B1u) >> 20;
					while (m_words[slot] != 0 && m_words[slot] != key)
						slot = (slot + 1) & (k_payload_table_slots - 1);

					if (m_words[slot] == 0)
					{
						m_words[slot] = key;
						++count;
					}
				}

				g_payload_buffers.table = m_words.data();
			}
		}

		~payload_scope_t()
		{
			g_payload_buffers = payload_buffers_t();
		}

		payload_scope_t(const payload_scope_t&) = delete;
		payload_scope_t& operator=(const payload_scope_t&) = delete;

	private:
		std::vector<uint32_t> m_words;
		std::vector<uint64_t> m_stream;
		std::vector<uint8_t> m_bytes;
	};

	// Keeps a register value opaque to the optimizer to prevent constant fold, vectorization, or spill.
	// MSVC x64 lacks inline asm, so chains there rely on non-closed-form math and a volatile sink store.
#if defined(__GNUC__) || defined(__clang__)
	#define JOBLET_BENCH_OPAQUE(value) asm volatile("" : "+r"(value))
#else
	#define JOBLET_BENCH_OPAQUE(value) ((void)0)
#endif

	// Out-of-line dispatcher for non-default payload kinds so the default spin loop stays inline.
	JOBLET_FORCE_NOINLINE inline void spin_payload(uint32_t weight)
	{
		const payload_kind_t kind = payload_kind_t(weight >> k_payload_kind_shift);
		const uint32_t num_iterations = weight & k_payload_weight_mask;
		const payload_buffers_t& buffers = g_payload_buffers;

		// Per-thread stack volatile sink prevents dead-code elimination without cross-thread contention.
		[[maybe_unused]] volatile uint64_t sink = 0;
		// One volatile store and one volatile load prevent if-conversion so the branch stays a branch.
		[[maybe_unused]] volatile uint32_t side0 = 0;
		[[maybe_unused]] volatile uint32_t side1 = 0;

		switch (kind)
		{
		case payload_kind_t::stack:
			break;

		case payload_kind_t::reg:
		{
			uint32_t value = num_iterations;
			for (uint32_t index = 0; index < num_iterations; ++index)
			{
				value = (value * 1664525u) + 1013904223u;
				JOBLET_BENCH_OPAQUE(value);
			}
			sink = value;
			break;
		}

		case payload_kind_t::ilp:
		{
			uint64_t v0 = num_iterations, v1 = 1, v2 = 2, v3 = 3, v4 = 4, v5 = 5, v6 = 6, v7 = 7;
			for (uint32_t index = 0; index < num_iterations; ++index)
			{
				v0 = (v0 + 0x9E37u) ^ (v0 >> 7);
				v1 = (v1 + 0x9E37u) ^ (v1 >> 7);
				v2 = (v2 + 0x9E37u) ^ (v2 >> 7);
				v3 = (v3 + 0x9E37u) ^ (v3 >> 7);
				v4 = (v4 + 0x9E37u) ^ (v4 >> 7);
				v5 = (v5 + 0x9E37u) ^ (v5 >> 7);
				v6 = (v6 + 0x9E37u) ^ (v6 >> 7);
				v7 = (v7 + 0x9E37u) ^ (v7 >> 7);
				JOBLET_BENCH_OPAQUE(v0);
				JOBLET_BENCH_OPAQUE(v1);
				JOBLET_BENCH_OPAQUE(v2);
				JOBLET_BENCH_OPAQUE(v3);
				JOBLET_BENCH_OPAQUE(v4);
				JOBLET_BENCH_OPAQUE(v5);
				JOBLET_BENCH_OPAQUE(v6);
				JOBLET_BENCH_OPAQUE(v7);
			}
			sink = v0 ^ v1 ^ v2 ^ v3 ^ v4 ^ v5 ^ v6 ^ v7;
			break;
		}

		case payload_kind_t::fp:
		{
			// Strict IEEE math prevents reassociation, so no inline barrier is needed.
			double value = double(num_iterations);
			for (uint32_t index = 0; index < num_iterations; ++index)
				value = (value * 1.0000001) + 0.5;
			sink = uint64_t(value);
			break;
		}

		case payload_kind_t::branch:
		{
			const uint32_t position = uint32_t(t_payload_cursor);
			uint32_t num_loaded = 0;
			for (uint32_t index = 0; index < num_iterations; ++index)
			{
				if ((buffers.random_bytes[(position + index) & (k_payload_random_bytes - 1)] & 1) != 0)
					side0 = index;
				else
					num_loaded += side1;
			}
			t_payload_cursor = position + num_iterations;
			sink = num_loaded;
			break;
		}

		case payload_kind_t::hash:
		{
			uint32_t key = uint32_t(t_payload_cursor++) | 1;
			uint32_t num_found = 0;
			for (uint32_t index = 0; index < num_iterations; ++index)
			{
				key ^= key << 13;
				key ^= key >> 17;
				key ^= key << 5;

				const uint32_t lookup = 1 + (key & (k_payload_table_slots - 1));
				uint32_t slot = (lookup * 0x9E3779B1u) >> 20;
				while (buffers.table[slot] != 0 && buffers.table[slot] != lookup)
					slot = (slot + 1) & (k_payload_table_slots - 1);

				num_found += buffers.table[slot] == lookup ? 1 : 0;
			}
			sink = num_found;
			break;
		}

		case payload_kind_t::chase_64k:
		case payload_kind_t::chase_4m:
		case payload_kind_t::chase_256m:
		{
			// Start each call on a distinct line so consecutive calls form independent chains.
			uint32_t word = uint32_t((t_payload_cursor++ * 2654435761ULL) % buffers.num_chase_lines) * 32;
			for (uint32_t index = 0; index < num_iterations; ++index)
				word = buffers.chase[word];
			sink = word;
			break;
		}

		case payload_kind_t::stream_64m:
		{
			uint64_t position = t_payload_cursor;
			uint64_t sum0 = 0, sum1 = 0, sum2 = 0, sum3 = 0;
			for (uint32_t index = 0; index < num_iterations; ++index)
			{
				const uint64_t* line = buffers.stream + (position & buffers.stream_mask);
				for (uint32_t word = 0; word < 16; word += 4)
				{
					sum0 += line[word];
					sum1 += line[word + 1];
					sum2 += line[word + 2];
					sum3 += line[word + 3];
				}
				position += 16;
			}
			t_payload_cursor = position;
			sink = sum0 ^ sum1 ^ sum2 ^ sum3;
			break;
		}
		}
	}

	// Default busy loop equivalent to Work Contracts' hash_task<N> to vary scheduler load.
	// Encoded payload kinds must route through spin_job<true>.
	inline void spin(uint32_t weight)
	{
		uint32_t value = weight;
		for (uint32_t index = 0; index < weight; ++index)
		{
			value = (value * 1664525u) + 1013904223u;
			benchmark::DoNotOptimize(value);
		}
	}

	// Dispatches encoded payloads when has_payload is true.
	// has_payload is a template parameter so non-payload rows compile with no extra branch;
	// an untaken branch in spin shifted loop layout enough to cost 2x on Zen+ at 32 threads.
	template<bool has_payload>
	inline void spin_job(uint32_t weight)
	{
		if constexpr (has_payload)
		{
			if ((weight >> k_payload_kind_shift) != 0) [[unlikely]]
			{
				spin_payload(weight);
				return;
			}
		}

		spin(weight);
	}

	// Registers <name>/payload:<kind>/job:<short|long> at 1 and max_threads with spin_job<true>.
	template<typename body_t>
	inline bool register_payload_rows(const char* name, body_t body)
	{
		const int64_t max_threads = int64_t(num_performance_cores());

		for (uint32_t kind_index = 0; kind_index < k_num_payload_kinds; ++kind_index)
		{
			for (const bool is_long : { false, true })
			{
				const payload_kind_t kind = payload_kind_t(kind_index);
				const uint32_t weight = payload_weight(kind, is_long);
				const std::string full_name = std::string(name) + "/payload:" + k_payload_kinds[kind_index].name + "/job:" + (is_long ? "long" : "short");

				benchmark::RegisterBenchmark(full_name.c_str(), [body, kind, weight](benchmark::State& state)
					{
						const payload_scope_t scope(kind);
						body(state, weight);
					})->ArgName("threads")->Arg(1)->Arg(max_threads)->UseManualTime();
			}
		}

		return true;
	}

	//////////////////////////////////////////////////////////////////////////
	// Streamed producer rows
	//
	// Shared constants and helpers for streamed producer-consumer rows where the producer adds work
	// inside the timed window so each consumer receives constant work at every thread count.

	// Single-writer per-thread counter on its own cache line.
	// Uses atomic with relaxed memory order so readers can sum it concurrently without a shared RMW line.
	struct alignas(k_false_sharing_size) padded_counter_t
	{
		std::atomic<uint64_t> value{ 0 };
	};

	// Single-writer increment; plain relaxed load and store avoid an unnecessary atomic RMW instruction.
	inline void bump(padded_counter_t& counter)
	{
		counter.value.store(counter.value.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
	}

	inline uint64_t total_of(const padded_counter_t* counters, uint32_t num_counters)
	{
		uint64_t total = 0;

		for (uint32_t index = 0; index < num_counters; ++index)
			total += counters[index].value.load(std::memory_order_relaxed);

		return total;
	}

	// Work per consumer; total streamed items scale with consumer count.
	static constexpr uint32_t k_stream_per_consumer = k_batch_size;

	// Residency cap (half a subtree) so the producer stays off the borrow path and matches seeded arms.
	static constexpr uint32_t k_max_resident = k_batch_size;

	// Streamed weights extend higher than seeded rows so one producer can stay ahead of many consumers;
	// 0 measures the producer-limited regime.
	static constexpr int64_t k_stream_weights[] = { 0, 256, 1024, 4096 };

	// Watchdog timeout for wait_for_room so a broken consumer fails the row instead of a hang.
	static constexpr std::chrono::milliseconds k_stream_stall_budget{ 2000 };

	// Sentinel returned by wait_for_room when k_stream_stall_budget expires.
	static constexpr uint64_t k_producer_stalled = ~uint64_t(0);

	// Waits until in-flight items drop below k_max_resident and returns the published removal count,
	// or k_producer_stalled on timeout.
	// Because the published count is a lower bound on removals, num_added - num_removed is an upper
	// bound on residency and guarantees the producer stays off the borrow path. Pauses between reads
	// limit cache-line traffic against consumers.
	inline uint64_t wait_for_room(const padded_counter_t* num_removed_published, uint32_t num_counters,
		uint64_t num_added)
	{
		static constexpr uint32_t k_pauses_per_read = 64;

		const bench_clock_t::time_point deadline = bench_clock_t::now() + k_stream_stall_budget;

		while (true)
		{
			const uint64_t num_removed = total_of(num_removed_published, num_counters);

			if ((num_added - num_removed) < k_max_resident)
				return num_removed;

			if (bench_clock_t::now() >= deadline) [[unlikely]]
				return k_producer_stalled;

			for (uint32_t index = 0; index < k_pauses_per_read; ++index)
				cpu_relax();
		}
	}

	// Returns the percentage of try_remove attempts that came up empty.
	// Read beside thread_cv to separate uneven work distribution from empty-poll overhead.
	inline double miss_percentage(const std::vector<uint64_t>& num_missed, const std::vector<uint64_t>& num_removed)
	{
		uint64_t total_missed = 0;
		uint64_t total_removed = 0;

		for (size_t index = 0; index < num_missed.size(); ++index)
		{
			total_missed += num_missed[index];
			total_removed += num_removed[index];
		}

		const uint64_t total_attempts = total_missed + total_removed;

		return total_attempts != 0 ? ((100.0 * double(total_missed)) / double(total_attempts)) : 0.0;
	}

	//////////////////////////////////////////////////////////////////////////
	// Invariants

	// Fails fast-path rows if the tree spilled in release builds where asserts are disabled.
	// Reads team.last_round_stats() so the unpinned main thread never touches the tree cache lines.
	template<class tree_type>
	inline void check_fast_path(benchmark::State& state, const basic_worker_team_t<tree_type>& team)
	{
		if (team.last_round_stats().num_spilled_joblets != 0)
			state.SkipWithError("Spilled, this is no longer measuring the fast path");
	}

	// Emits barrier_parks when any worker parked between rounds so wake-up cost is visible.
	template<class tree_type>
	inline void report_barrier_parks(benchmark::State& state, const basic_worker_team_t<tree_type>& team)
	{
		const uint64_t num_parks = team.num_blocking_waits();
		if (num_parks != 0)
			state.counters["barrier_parks"] = double(num_parks);
	}

	// Drains all resident and spilled joblets between iterations and fails the row if any remain.
	// Repeats across rounds because best-effort try_remove can return nullptr on contention or stale
	// relaxed spill-count loads.
	template<class tree_type>
	inline void drain_tree(benchmark::State& state, basic_worker_team_t<tree_type>& team)
	{
		static constexpr uint32_t k_max_drain_attempts = 64;

		// Caller must own a tree; a null dereference fails loudly rather than a silent skip.
		tree_type& tree = *team.tree();

		for (uint32_t attempt = 0; attempt < k_max_drain_attempts; ++attempt)
		{
			team.run([&team, &tree](uint32_t thread_index)
				{
					auto& context = team.context(thread_index);

					while (tree.try_remove(context) != nullptr)
						;
				});

			// Uses stats read by the last worker out so the main thread never touches the tree.
			if (team.last_round_stats().num_total_joblets == 0)
				return;
		}

		state.SkipWithError("Tree did not drain");
	}
}
