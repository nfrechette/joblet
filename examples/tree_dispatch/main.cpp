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

// Runtime ISA dispatch via joblet::dispatch.
//
// Link against joblet::dispatch and include joblet/joblet_dispatch.h instead of
// joblet/joblet_tree.h. The library compiles portable and fast 4-priority tree builds into separate
// object files (armv8-a vs armv8.2-a+rcpc on Android arm64; baseline vs x86-64-v3 on x86-64) and
// selects the fastest runnable build at load time. Each build provides both single-domain and
// multi-domain topologies. See docs/integration.md.

#include <joblet/joblet_dispatch.h>

#include <cstdint>
#include <cstdio>
#include <vector>

using namespace joblet;

namespace
{
	struct job_t : joblet_t
	{
		uint32_t priority = 0;
		bool has_run = false;
	};

	const char* topology_name(const joblet_dispatch_table_t& table)
	{
		return table.topology == joblet_dispatch_topology_t::multi_domain ? "tree of domains" : "default tree";
	}

	bool run_jobs(const joblet_dispatch_table_t& table)
	{
		constexpr uint32_t k_num_jobs = 1000;

		// Declare tree before context so context flushes and destroys before the tree destructor runs.
		joblet_dispatch_tree_t tree;

		// Multi-domain trees take an array of per-domain subtree counts.
		const uint32_t domain_sizes[] = { 1 };

		const bool is_built = table.topology == joblet_dispatch_topology_t::multi_domain
			? tree.initialize(table, domain_sizes, 1)
			: tree.initialize(table, 1);

		if (!is_built)
		{
			printf("%s, %s: failed to build the tree\n", table.name, topology_name(table));
			return false;
		}

		joblet_dispatch_thread_context_t context;

		if (!context.initialize(tree, 0))
		{
			printf("%s, %s: failed to register the thread with the tree\n", table.name, topology_name(table));
			return false;
		}

		std::vector<job_t> jobs(k_num_jobs);

		for (uint32_t job_index = 0; job_index < k_num_jobs; ++job_index)
		{
			jobs[job_index].priority = job_index % k_dispatch_num_priorities;
			tree.add(context, jobs[job_index], jobs[job_index].priority);
		}

		// Single-threaded removal on one subtree drains strictly in priority order.
		uint32_t num_jobs_run = 0;
		uint32_t last_priority = 0;
		bool in_priority_order = true;

		while (joblet_t* joblet = tree.try_remove(context))
		{
			job_t* job = static_cast<job_t*>(joblet);

			if (job->priority < last_priority)
				in_priority_order = false;

			last_priority = job->priority;
			job->has_run = true;
			++num_jobs_run;
		}

		context.flush();
		const joblet_dispatch_stats_t stats = tree.get_stats();

		bool success = num_jobs_run == k_num_jobs && in_priority_order && stats.num_total_joblets == 0;

		for (const job_t& job : jobs)
		{
			if (!job.has_run)
				success = false;
		}

		printf("%s, %s: ran %u of %u jobs, %s, the tree holds %u joblets\n", table.name, topology_name(table), num_jobs_run, k_num_jobs,
			in_priority_order ? "in priority order" : "NOT in priority order", stats.num_total_joblets);

		return success;
	}

	void print_features(const char* label, const joblet_cpu_features_t& features)
	{
		printf("%s: ARM LSE %s, ARM RCpc %s, x86-64-v3 %s\n", label,
			features.arm_lse ? "yes" : "no",
			features.arm_rcpc ? "yes" : "no",
			features.x86_64_v3 ? "yes" : "no");
	}
}

int main()
{
	const joblet_cpu_features_t cpu = detect_cpu_features();
	print_features("this CPU       ", cpu);

	const joblet_dispatch_table_t* const tables[] = {
		&get_fast_dispatch_table(),
		&get_portable_dispatch_table(),
	};

	for (const joblet_dispatch_table_t* table : tables)
	{
		printf("%-8s build : needs ARM LSE %s, ARM RCpc %s, x86-64-v3 %s\n", table->name,
			table->required_features.arm_lse ? "yes" : "no",
			table->required_features.arm_rcpc ? "yes" : "no",
			table->required_features.x86_64_v3 ? "yes" : "no");
	}

	// Fetch the load-time selected tables for both topologies.
	const joblet_dispatch_table_t& selected_table = get_dispatch_table();
	const joblet_dispatch_table_t& selected_domain_table = get_dispatch_table(joblet_dispatch_topology_t::multi_domain);
	printf("selected build: %s\n", selected_table.name);

	// Verify the selected build in both topologies, plus any other build this CPU can run.
	bool success = run_jobs(selected_table);
	success = run_jobs(selected_domain_table) && success;

	for (const joblet_dispatch_table_t* table : tables)
	{
		if (table != &selected_table && can_run_dispatch_table(*table, cpu))
		{
			success = run_jobs(*table) && success;
			success = run_jobs(table == &get_fast_dispatch_table() ? get_fast_dispatch_table(joblet_dispatch_topology_t::multi_domain) : get_portable_dispatch_table(joblet_dispatch_topology_t::multi_domain)) && success;
		}
	}

	if (!success)
	{
		printf("FAILED\n");
		return 1;
	}

	printf("OK\n");
	return 0;
}
