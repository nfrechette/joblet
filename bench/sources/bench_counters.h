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

// Raw per-thread CPU performance counters, read in-process around timed regions.
//
// Timers show only duration, and Instruments CPU Counters reports only process-wide top-down
// buckets. Per-thread hardware counters let benchmarks verify cache-line contention and stall
// causes around one specific loop.
//
// On macOS, this header binds private kperf and kperfdata frameworks via dlopen/dlsym (requires
// root and may break on OS updates). On Android, it uses perf_event_open. Without
// JOBLET_BENCH_COUNTERS it compiles to an unavailable stub, so ordinary builds stay unaffected.
//
// Kept out of bench_utils.h so portable files stay independent of platform-specific counter code.

#include <cstdint>

#if defined(JOBLET_BENCH_COUNTERS) && defined(__APPLE__)
	#include <cstdio>
	#include <cstring>
	#include <dlfcn.h>
#elif defined(JOBLET_BENCH_COUNTERS) && defined(__ANDROID__)
	#include <atomic>
	#include <cstring>
	#include <linux/perf_event.h>
	#include <sched.h>
	#include <sys/ioctl.h>
	#include <sys/syscall.h>
	#include <unistd.h>
#endif

namespace joblet_bench
{
	// Firestorm cores expose eight configurable counters, and kpep rejects larger sets as a whole.
	static constexpr uint32_t k_max_counter_events = 8;

	// One per-thread snapshot of all active counters. Counters are monotonic, so callers always
	// subtract two snapshots to measure a region.
	struct counter_values_t
	{
		uint64_t values[k_max_counter_events] = {};

		counter_values_t operator-(const counter_values_t& rhs) const
		{
			counter_values_t out;
			for (uint32_t i = 0; i < k_max_counter_events; ++i)
				out.values[i] = values[i] - rhs.values[i];
			return out;
		}
	};

#if defined(JOBLET_BENCH_COUNTERS) && defined(__APPLE__)

	//////////////////////////////////////////////////////////////////////////
	// Live macOS implementation

	namespace counter_impl
	{
		// Keep kpep handles opaque because their private layouts can change across macOS releases.
		using kpep_db_t = void;
		using kpep_config_t = void;
		using kpep_event_t = void;

		struct api_t
		{
			int (*kpep_db_create)(const char*, kpep_db_t**) = nullptr;
			void (*kpep_db_free)(kpep_db_t*) = nullptr;
			int (*kpep_db_event)(kpep_db_t*, const char*, kpep_event_t**) = nullptr;
			int (*kpep_config_create)(kpep_db_t*, kpep_config_t**) = nullptr;
			void (*kpep_config_free)(kpep_config_t*) = nullptr;
			int (*kpep_config_add_event)(kpep_config_t*, kpep_event_t**, uint32_t, uint32_t*) = nullptr;
			int (*kpep_config_force_counters)(kpep_config_t*) = nullptr;
			int (*kpep_config_kpc_count)(kpep_config_t*, size_t*) = nullptr;
			int (*kpep_config_kpc_classes)(kpep_config_t*, uint32_t*) = nullptr;
			int (*kpep_config_kpc_map)(kpep_config_t*, size_t*, size_t) = nullptr;
			int (*kpep_config_kpc)(kpep_config_t*, uint64_t*, size_t) = nullptr;

			int (*kpc_force_all_ctrs_set)(int) = nullptr;
			int (*kpc_set_counting)(uint32_t) = nullptr;
			int (*kpc_set_thread_counting)(uint32_t) = nullptr;
			int (*kpc_set_config)(uint32_t, void*) = nullptr;
			int (*kpc_get_thread_counters)(uint32_t, uint32_t, uint64_t*) = nullptr;
			uint32_t (*kpc_get_counter_count)(uint32_t) = nullptr;
		};

		template<typename fn_t>
		inline bool bind_symbol(void* lib, const char* name, fn_t& out)
		{
			out = reinterpret_cast<fn_t>(dlsym(lib, name));
			return out != nullptr;
		}
	}

	// Process-wide counter session for macOS.
	//
	// kpc_set_thread_counting enables counters for all threads at once, so construct one session
	// and read from any worker. read() only issues a syscall on fixed state and needs no lock.
	class counter_session_t
	{
	public:
		// Binds frameworks and enables event_names. Records errors instead of an abort so rows can
		// skip cleanly when the process lacks root privileges.
		counter_session_t(const char* const* event_names, uint32_t num_events)
		{
			if (num_events > k_max_counter_events)
			{
				m_error = "more events requested than the hardware has counters";
				return;
			}

			if (!bind_frameworks())
				return;

			// Null name selects the event database for the current Apple Silicon CPU.
			if (m_api.kpep_db_create(nullptr, &m_db) != 0)
			{
				m_error = "kpep_db_create failed";
				return;
			}

			if (m_api.kpep_config_create(m_db, &m_config) != 0)
			{
				m_error = "kpep_config_create failed";
				return;
			}

			m_api.kpep_config_force_counters(m_config);

			for (uint32_t i = 0; i < num_events; ++i)
			{
				counter_impl::kpep_event_t* event = nullptr;
				if (m_api.kpep_db_event(m_db, event_names[i], &event) != 0)
				{
					m_error = "unknown event name for this CPU";
					m_bad_event = event_names[i];
					return;
				}

				if (m_api.kpep_config_add_event(m_config, &event, 0, nullptr) != 0)
				{
					// Some events share a hardware counter slot and cannot be enabled together.
					m_error = "event could not be assigned a counter alongside the others";
					m_bad_event = event_names[i];
					return;
				}

				m_event_names[i] = event_names[i];
			}

			m_num_events = num_events;

			size_t register_count = 0;
			uint64_t registers[k_max_counter_events * 4] = {};
			m_api.kpep_config_kpc_classes(m_config, &m_classes);
			m_api.kpep_config_kpc_count(m_config, &register_count);
			m_api.kpep_config_kpc_map(m_config, m_counter_map, sizeof(m_counter_map));
			m_api.kpep_config_kpc(m_config, registers, sizeof(registers));

			// Calls below require root. force_all_ctrs takes hardware counters from other users.
			if (m_api.kpc_force_all_ctrs_set(1) != 0)
			{
				m_error = "kpc_force_all_ctrs_set failed, run as root";
				return;
			}

			if (m_api.kpc_set_config(m_classes, registers) != 0)
			{
				m_error = "kpc_set_config failed";
				return;
			}

			if (m_api.kpc_set_counting(m_classes) != 0)
			{
				m_error = "kpc_set_counting failed";
				return;
			}

			if (m_api.kpc_set_thread_counting(m_classes) != 0)
			{
				m_error = "kpc_set_thread_counting failed";
				return;
			}

			m_buffer_count = m_api.kpc_get_counter_count(m_classes);
			m_available = true;
		}

		~counter_session_t()
		{
			// Leave kernel counters active until process exit so teardown cannot race worker reads.
			if (m_config != nullptr)
				m_api.kpep_config_free(m_config);

			if (m_db != nullptr)
				m_api.kpep_db_free(m_db);
		}

		counter_session_t(const counter_session_t&) = delete;
		counter_session_t& operator=(const counter_session_t&) = delete;

		// True when counters are active. Callers must skip rows when false instead of report zeroes.
		bool is_available() const { return m_available; }

		// Reason setup failed, or empty string on success.
		const char* error() const { return m_error; }

		// Event name that caused setup failure, when applicable.
		const char* bad_event() const { return m_bad_event; }

		uint32_t num_events() const { return m_num_events; }
		const char* event_name(uint32_t index) const { return m_event_names[index]; }

		// Reads this thread's counters and maps kernel slots back to caller event order.
		// Positional reads without m_counter_map silently return values from the wrong events.
		counter_values_t read() const
		{
			counter_values_t out;
			if (!m_available) [[unlikely]]
				return out;

			uint64_t buffer[k_max_counter_events * 4] = {};
			if (m_api.kpc_get_thread_counters(0, m_buffer_count, buffer) != 0) [[unlikely]]
				return out;

			for (uint32_t i = 0; i < m_num_events; ++i)
				out.values[i] = buffer[m_counter_map[i]];

			return out;
		}

	private:
		bool bind_frameworks()
		{
			// Both frameworks live only in the dyld shared cache (no files on disk).
			void* kperfdata = dlopen("/System/Library/PrivateFrameworks/kperfdata.framework/kperfdata", RTLD_LAZY);
			void* kperf = dlopen("/System/Library/PrivateFrameworks/kperf.framework/kperf", RTLD_LAZY);

			if (kperfdata == nullptr || kperf == nullptr)
			{
				m_error = "could not load kperf/kperfdata";
				return false;
			}

			using namespace counter_impl;

			bool ok = true;
			ok &= bind_symbol(kperfdata, "kpep_db_create", m_api.kpep_db_create);
			ok &= bind_symbol(kperfdata, "kpep_db_free", m_api.kpep_db_free);
			ok &= bind_symbol(kperfdata, "kpep_db_event", m_api.kpep_db_event);
			ok &= bind_symbol(kperfdata, "kpep_config_create", m_api.kpep_config_create);
			ok &= bind_symbol(kperfdata, "kpep_config_free", m_api.kpep_config_free);
			ok &= bind_symbol(kperfdata, "kpep_config_add_event", m_api.kpep_config_add_event);
			ok &= bind_symbol(kperfdata, "kpep_config_force_counters", m_api.kpep_config_force_counters);
			ok &= bind_symbol(kperfdata, "kpep_config_kpc_count", m_api.kpep_config_kpc_count);
			ok &= bind_symbol(kperfdata, "kpep_config_kpc_classes", m_api.kpep_config_kpc_classes);
			ok &= bind_symbol(kperfdata, "kpep_config_kpc_map", m_api.kpep_config_kpc_map);
			ok &= bind_symbol(kperfdata, "kpep_config_kpc", m_api.kpep_config_kpc);
			ok &= bind_symbol(kperf, "kpc_force_all_ctrs_set", m_api.kpc_force_all_ctrs_set);
			ok &= bind_symbol(kperf, "kpc_set_counting", m_api.kpc_set_counting);
			ok &= bind_symbol(kperf, "kpc_set_thread_counting", m_api.kpc_set_thread_counting);
			ok &= bind_symbol(kperf, "kpc_set_config", m_api.kpc_set_config);
			ok &= bind_symbol(kperf, "kpc_get_thread_counters", m_api.kpc_get_thread_counters);
			ok &= bind_symbol(kperf, "kpc_get_counter_count", m_api.kpc_get_counter_count);

			if (!ok)
			{
				m_error = "kperf/kperfdata are present but a symbol is missing, the private API has moved";
				return false;
			}

			return true;
		}

		counter_impl::api_t m_api;
		counter_impl::kpep_db_t* m_db = nullptr;
		counter_impl::kpep_config_t* m_config = nullptr;

		size_t m_counter_map[k_max_counter_events] = {};
		const char* m_event_names[k_max_counter_events] = {};
		uint32_t m_num_events = 0;
		uint32_t m_classes = 0;
		uint32_t m_buffer_count = 0;

		bool m_available = false;
		const char* m_error = "";
		const char* m_bad_event = "";
	};

#elif defined(JOBLET_BENCH_COUNTERS) && defined(__ANDROID__)

	//////////////////////////////////////////////////////////////////////////
	// Android implementation
	//
	// Uses perf_event_open for user-mode per-thread counters without root when the kernel allows
	// it. Cycle counts stay valid even when thermal throttle shifts CPU frequency mid-window.
	//
	// Heterogeneous phones expose one PMU per core cluster, and counters count only on their own
	// PMU. SELinux hides the CPU-to-PMU map, so the first thread on each core probes dynamic PMU
	// types with a short loop and caches the result. Pinned workers stay on their chosen PMU.
	// Reads where time_enabled != time_running return zeroes so partial counts never look valid.

	namespace counter_impl
	{
		struct arm_event_t
		{
			const char* name;
			uint64_t number;
		};

		// Architected Arm PMUv3 event numbers. The last three are optional; a core without one
		// rejects the whole group.
		static constexpr arm_event_t k_arm_events[] = {
			{ "CPU_CYCLES", 0x11 },
			{ "INST_RETIRED", 0x08 },
			{ "L1D_CACHE_REFILL_RD", 0x42 },
			{ "L1D_CACHE_REFILL_WR", 0x43 },
			{ "L1D_CACHE_WB", 0x15 },
			{ "L2D_CACHE_REFILL", 0x17 },
			{ "BR_RETIRED", 0x21 },
			{ "BR_MIS_PRED_RETIRED", 0x22 },
			{ "STALL_FRONTEND", 0x23 },
			{ "STALL_BACKEND", 0x24 },
			{ "LDREX_SPEC", 0x6C },
			{ "STREX_PASS_SPEC", 0x6D },
			{ "STREX_FAIL_SPEC", 0x6E },
		};

		inline bool find_arm_event(const char* name, uint64_t& number)
		{
			for (const arm_event_t& event : k_arm_events)
			{
				if (std::strcmp(event.name, name) == 0)
				{
					number = event.number;
					return true;
				}
			}
			return false;
		}

		// Opens one user-mode counter on the caller thread. Pins the group leader so the kernel
		// refuses to multiplex the group across hardware counters.
		inline int open_counter(uint32_t type, uint64_t config, int group_fd)
		{
			perf_event_attr attr;
			std::memset(&attr, 0, sizeof(attr));
			attr.size = sizeof(attr);
			attr.type = type;
			attr.config = config;
			attr.disabled = group_fd == -1 ? 1 : 0;
			attr.pinned = group_fd == -1 ? 1 : 0;
			attr.exclude_kernel = 1;
			attr.exclude_hv = 1;
			attr.read_format = PERF_FORMAT_GROUP | PERF_FORMAT_TOTAL_TIME_ENABLED | PERF_FORMAT_TOTAL_TIME_RUNNING;
			return int(syscall(SYS_perf_event_open, &attr, 0, -1, group_fd, 0));
		}

		// Returns the dynamic PMU type (types >= 6, after fixed types 0..5) whose cycle counter
		// increments on the caller thread's core, or 0 if none works.
		inline uint32_t probe_pmu_type()
		{
			for (uint32_t type = 6; type < 64; ++type)
			{
				const int fd = open_counter(type, 0x11, -1);
				if (fd < 0)
					continue;

				ioctl(fd, PERF_EVENT_IOC_ENABLE, 0);
				volatile uint64_t sink = 0;
				for (uint32_t iteration = 0; iteration < 100000; ++iteration)
					sink = sink + iteration;
				ioctl(fd, PERF_EVENT_IOC_DISABLE, 0);

				uint64_t buffer[4] = {};
				const bool is_read = ::read(fd, buffer, sizeof(buffer)) == ssize_t(sizeof(buffer));
				close(fd);

				// buffer layout: [nr, time_enabled, time_running, cycles]
				if (is_read && buffer[2] != 0 && buffer[3] != 0)
					return type;
			}
			return 0;
		}

		// Caches the probed PMU type per CPU index across threads.
		inline uint32_t pmu_type_for_cpu(int cpu)
		{
			static std::atomic<uint32_t> types[256] = {};
			if (cpu < 0 || cpu >= 256)
				return probe_pmu_type();

			uint32_t type = types[cpu].load(std::memory_order_relaxed);
			if (type == 0)
			{
				type = probe_pmu_type();
				types[cpu].store(type, std::memory_order_relaxed);
			}
			return type;
		}
	}

	// Validates event names once; each thread opens a thread-local counter group on first read and
	// closes it on thread exit.
	class counter_session_t
	{
	public:
		counter_session_t(const char* const* event_names, uint32_t num_events)
		{
			if (num_events > k_max_counter_events)
			{
				m_error = "more events requested than the hardware has counters";
				return;
			}

			for (uint32_t i = 0; i < num_events; ++i)
			{
				if (!counter_impl::find_arm_event(event_names[i], m_event_numbers[i]))
				{
					m_error = "unknown event name for this CPU";
					m_bad_event = event_names[i];
					return;
				}
				m_event_names[i] = event_names[i];
			}
			m_num_events = num_events;

			// Fail fast if perf_event_paranoid > 2 blocks user-mode counters.
			const int fd = counter_impl::open_counter(PERF_TYPE_HARDWARE, PERF_COUNT_HW_CPU_CYCLES, -1);
			if (fd < 0)
			{
				m_error = "perf_event_open refused a user cycle counter, see /proc/sys/kernel/perf_event_paranoid";
				return;
			}
			close(fd);

			m_available = true;
		}

		counter_session_t(const counter_session_t&) = delete;
		counter_session_t& operator=(const counter_session_t&) = delete;

		bool is_available() const { return m_available; }
		const char* error() const { return m_error; }
		const char* bad_event() const { return m_bad_event; }
		uint32_t num_events() const { return m_num_events; }
		const char* event_name(uint32_t index) const { return m_event_names[index]; }

		// Reads this thread's counters.
		counter_values_t read() const
		{
			counter_values_t out;
			if (!m_available) [[unlikely]]
				return out;

			thread_group_t& group = thread_group();
			if (!group.is_open() && !group.open(*this)) [[unlikely]]
				return out;

			uint64_t buffer[3 + k_max_counter_events] = {};
			const ssize_t size = ssize_t((3 + m_num_events) * sizeof(uint64_t));
			if (::read(group.fds[0], buffer, sizeof(buffer)) != size) [[unlikely]]
				return out;

			// Reject reads where time_enabled != time_running (multiplexed or migrated group).
			if (buffer[1] != buffer[2]) [[unlikely]]
				return out;

			for (uint32_t i = 0; i < m_num_events; ++i)
				out.values[i] = buffer[3 + i];
			return out;
		}

	private:
		struct thread_group_t
		{
			int fds[k_max_counter_events] = { -1, -1, -1, -1, -1, -1, -1, -1 };
			bool is_failed = false;

			bool is_open() const { return fds[0] >= 0; }

			bool open(const counter_session_t& session)
			{
				if (is_failed)
					return false;

				const uint32_t type = counter_impl::pmu_type_for_cpu(sched_getcpu());
				for (uint32_t i = 0; type != 0 && i < session.m_num_events; ++i)
				{
					fds[i] = counter_impl::open_counter(type, session.m_event_numbers[i], i == 0 ? -1 : fds[0]);
					if (fds[i] < 0)
						break;
				}

				if (type == 0 || fds[session.m_num_events - 1] < 0)
				{
					close_all();
					is_failed = true;
					return false;
				}

				ioctl(fds[0], PERF_EVENT_IOC_ENABLE, PERF_IOC_FLAG_GROUP);
				return true;
			}

			void close_all()
			{
				for (int& fd : fds)
				{
					if (fd >= 0)
						close(fd);
					fd = -1;
				}
			}

			~thread_group_t() { close_all(); }
		};

		static thread_group_t& thread_group()
		{
			static thread_local thread_group_t group;
			return group;
		}

		uint64_t m_event_numbers[k_max_counter_events] = {};
		const char* m_event_names[k_max_counter_events] = {};
		uint32_t m_num_events = 0;

		bool m_available = false;
		const char* m_error = "";
		const char* m_bad_event = "";
	};

#else

	//////////////////////////////////////////////////////////////////////////
	// Stub implementation
	//
	// Matches the live API so benchmarks need no #if around call sites and only check is_available().

	class counter_session_t
	{
	public:
		counter_session_t(const char* const* /*event_names*/, uint32_t /*num_events*/) {}

		counter_session_t(const counter_session_t&) = delete;
		counter_session_t& operator=(const counter_session_t&) = delete;

		bool is_available() const { return false; }
		const char* error() const { return "built without -counters"; }
		const char* bad_event() const { return ""; }
		uint32_t num_events() const { return 0; }
		const char* event_name(uint32_t /*index*/) const { return ""; }
		counter_values_t read() const { return counter_values_t(); }
	};

#endif

	//////////////////////////////////////////////////////////////////////////
	// Event sets
	//
	// Apple event names come from /usr/share/kpep; Android sets use Arm architected PMUv3 names.

#if defined(__ANDROID__)
	// Default six events for Android. Arm has no counter for speculative-only misses, so there is
	// no _NONSPEC pair.
	static constexpr const char* k_default_counter_events[] = {
		"CPU_CYCLES",
		"INST_RETIRED",
		"L1D_CACHE_REFILL_RD",
		"L1D_CACHE_REFILL_WR",
		"L1D_CACHE_WB",
		"BR_MIS_PRED_RETIRED",
	};

	// Branch mispredicts against all retired branches.
	static constexpr const char* k_mispredict_counter_events[] = {
		"CPU_CYCLES",
		"INST_RETIRED",
		"BR_RETIRED",
		"BR_MIS_PRED_RETIRED",
	};

	// Exclusive LL/SC events beside L1D writebacks. LSE far atomics count in neither LL/SC event,
	// so those columns read zero on an LSE build's descent path.
	static constexpr const char* k_contention_counter_events[] = {
		"CPU_CYCLES",
		"INST_RETIRED",
		"LDREX_SPEC",
		"STREX_PASS_SPEC",
		"STREX_FAIL_SPEC",
		"L1D_CACHE_WB",
	};

	// Front-end and back-end stall cycles.
	static constexpr const char* k_stall_counter_events[] = {
		"CPU_CYCLES",
		"INST_RETIRED",
		"STALL_FRONTEND",
		"STALL_BACKEND",
	};
#else

	// Default six events for Apple Silicon. Carries both total and _NONSPEC (retired) L1D misses so
	// their difference isolates speculative traffic from retired cache misses.
	static constexpr const char* k_default_counter_events[] = {
		"CORE_ACTIVE_CYCLE",
		"INST_ALL",
		"L1D_CACHE_MISS_LD",
		"L1D_CACHE_MISS_ST",
		"L1D_CACHE_MISS_LD_NONSPEC",
		"L1D_CACHE_MISS_ST_NONSPEC",
	};

	// Alternate set that replaces L1D load misses with BRANCH_MISPRED_NONSPEC because hardware
	// counter constraints do not allow both at once. Compares branch mispredicts against
	// speculative store misses.
	static constexpr const char* k_mispredict_counter_events[] = {
		"CORE_ACTIVE_CYCLE",
		"INST_ALL",
		"L1D_CACHE_MISS_ST",
		"L1D_CACHE_MISS_ST_NONSPEC",
		"BRANCH_MISPRED_NONSPEC",
	};

	// Contention set for coherence writebacks, cas outcomes, and barrier instructions.
	//
	// Miss counters cannot see Shared-to-Exclusive upgrades on resident lines; L1D_CACHE_WRITEBACK
	// shows line transfers from the core that evicts the line. ATOMIC_OR_EXCLUSIVE_FAIL/SUCC count
	// cas only, so they read zero on the LSE descent (ldadd/ldset/ldclr) and 2.000 successes per
	// add on the spill path. INST_BARRIER reads zero because acquire/release compile to ldar/stlr
	// rather than dmb. These zero columns detect regressions if code generation changes.
	static constexpr const char* k_contention_counter_events[] = {
		"CORE_ACTIVE_CYCLE",
		"INST_ALL",
		"ATOMIC_OR_EXCLUSIVE_FAIL",
		"ATOMIC_OR_EXCLUSIVE_SUCC",
		"INST_BARRIER",
		"L1D_CACHE_WRITEBACK",
	};

	// Stall set for pipeline back-pressure on L1-resident paths (see docs/details/descent_and_tail_calls.md,
	// "Why the shallowest walk costs most, and only in a drain loop").
	//
	// Separates dispatch back-pressure (MAP_STALL_DISPATCH, which accounts for the shallow-exit gap
	// in bm_remove_hit) from front-end bubbles (MAP_DISPATCH_BUBBLE), empty scheduler
	// (SCHEDULE_EMPTY), and store-load memory-order violations (ST_MEM_ORDER_VIOL_LD_NONSPEC).
	static constexpr const char* k_stall_counter_events[] = {
		"CORE_ACTIVE_CYCLE",
		"INST_ALL",
		"ST_MEM_ORDER_VIOL_LD_NONSPEC",
		"SCHEDULE_EMPTY",
		"MAP_STALL_DISPATCH",
		"MAP_DISPATCH_BUBBLE",
	};
#endif

	static constexpr uint32_t k_num_default_counter_events =
		static_cast<uint32_t>(sizeof(k_default_counter_events) / sizeof(k_default_counter_events[0]));

	static constexpr uint32_t k_num_mispredict_counter_events =
		static_cast<uint32_t>(sizeof(k_mispredict_counter_events) / sizeof(k_mispredict_counter_events[0]));

	static constexpr uint32_t k_num_contention_counter_events =
		static_cast<uint32_t>(sizeof(k_contention_counter_events) / sizeof(k_contention_counter_events[0]));

	static constexpr uint32_t k_num_stall_counter_events =
		static_cast<uint32_t>(sizeof(k_stall_counter_events) / sizeof(k_stall_counter_events[0]));
}
