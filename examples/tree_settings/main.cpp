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

// Run two trees with different compile-time settings in one program.
//
// joblet_tree_t takes a settings struct as its second template argument (default:
// joblet_tree_settings_t). Derive from joblet_tree_settings_t and hide only the constants you want
// to change.
//
// Settings are part of the tree and context types, so different trees coexist safely and a context
// cannot bind to a tree with mismatched settings. Here, one tree uses default settings for
// independent jobs, and a second tree disables two features for a serial dependency chain.

#include <joblet/joblet_tree.h>

#include <cstdint>
#include <cstdio>
#include <type_traits>
#include <vector>

using namespace joblet;

namespace
{
	// Override only the settings that differ from joblet_tree_settings_t. Each hidden constant must
	// keep its exact type and stay constexpr, or the tree concept rejects the struct.
	struct chain_settings_t : joblet_tree_settings_t
	{
		// Clear the subtree bit immediately when the cached leaf empties. This avoids stale bits when
		// idle workers poll continuously on a serial chain. Callers that park idle workers should keep
		// the default (true).
		static constexpr bool k_defer_cached_leaf_clear = false;

		// Skip the per-call context validity check because this program checks initialize() once.
		// With this off, an unbound context causes undefined behavior.
		static constexpr bool k_validate_context = false;
	};

	// Default tree type: equivalent to joblet_tree_t<4, joblet_tree_settings_t>.
	using job_tree_t = joblet_tree_t<4>;
	using job_context_t = job_tree_t::thread_context_t;

	// Chain tree type and its context type.
	using chain_tree_t = joblet_tree_t<4, chain_settings_t>;
	using chain_context_t = chain_tree_t::thread_context_t;

	// Stats do not depend on settings, so both trees share one stats type.
	using tree_stats_t = job_tree_t::tree_stats_t;
	static_assert(std::is_same_v<tree_stats_t, chain_tree_t::tree_stats_t>);

	static_assert(!std::is_same_v<job_tree_t, chain_tree_t>);
	static_assert(!std::is_same_v<job_context_t, chain_context_t>);

	// Unchanged constants keep their defaults from joblet_tree_settings_t.
	static_assert(std::is_same_v<chain_tree_t::settings_type, chain_settings_t>);
	static_assert(chain_settings_t::k_split_drain == joblet_tree_settings_t::k_split_drain);
	static_assert(chain_settings_t::k_relaxed_priority_walk == joblet_tree_settings_t::k_relaxed_priority_walk);

	// Verify at compile time that contexts bind only to their own tree type.
	template<class tree_type, class context_type>
	constexpr bool k_can_bind = requires(tree_type& tree, context_type& context) { context.initialize(tree); };

	static_assert(k_can_bind<job_tree_t, job_context_t>);
	static_assert(k_can_bind<chain_tree_t, chain_context_t>);
	static_assert(!k_can_bind<job_tree_t, chain_context_t>);
	static_assert(!k_can_bind<chain_tree_t, job_context_t>);

	struct job_t : joblet_t
	{
		uint32_t input = 0;
		uint32_t output = 0;
		bool has_run = false;
	};

	// One link in a serial chain: each step adds its successor when it runs.
	struct step_t : joblet_t
	{
		step_t* next = nullptr;
		uint32_t index = 0;
	};

	// Order-dependent hash that fails if steps execute out of sequence.
	uint64_t fold(uint64_t value, uint32_t index)
	{
		return (value * 31) + index + 1;
	}

	void print_settings(const char* name, bool defer_cached_leaf_clear, bool validate_context)
	{
		printf("%s: k_defer_cached_leaf_clear = %s, k_validate_context = %s\n",
			name, defer_cached_leaf_clear ? "true" : "false", validate_context ? "true" : "false");
	}
}

int main()
{
	constexpr uint32_t k_num_jobs = 1000;
	constexpr uint32_t k_num_steps = 1000;

	print_settings("job tree  ", job_tree_t::settings_type::k_defer_cached_leaf_clear, job_tree_t::settings_type::k_validate_context);
	print_settings("chain tree", chain_tree_t::settings_type::k_defer_cached_leaf_clear, chain_tree_t::settings_type::k_validate_context);

	job_tree_t job_tree(1);
	chain_tree_t chain_tree(1);

	if (!job_tree.is_valid() || !chain_tree.is_valid())
	{
		printf("failed to build the trees\n");
		return 1;
	}

	// One thread that uses two trees needs one context per tree. Because chain_tree disables
	// k_validate_context, this check is the only validation chain_context receives.
	job_context_t job_context;
	chain_context_t chain_context;

	if (!job_context.initialize(job_tree) || !chain_context.initialize(chain_tree))
	{
		printf("failed to register the thread with the trees\n");
		return 1;
	}

	// Run independent jobs in job_tree.
	std::vector<job_t> jobs(k_num_jobs);

	for (uint32_t job_index = 0; job_index < k_num_jobs; ++job_index)
	{
		jobs[job_index].input = job_index;
		job_tree.add(job_context, jobs[job_index], uint32_t(joblet_priority_t::normal));
	}

	uint32_t num_jobs_run = 0;

	while (joblet_t* joblet = job_tree.try_remove(job_context))
	{
		job_t* job = static_cast<job_t*>(joblet);
		job->output = job->input * job->input;
		job->has_run = true;

		++num_jobs_run;
	}

	// Run the serial chain in chain_tree. Settings change internal behavior, not the add/remove API.
	std::vector<step_t> steps(k_num_steps);

	for (uint32_t step_index = 0; step_index < k_num_steps; ++step_index)
	{
		steps[step_index].index = step_index;
		steps[step_index].next = step_index + 1 < k_num_steps ? &steps[step_index + 1] : nullptr;
	}

	chain_tree.add(chain_context, steps[0], uint32_t(joblet_priority_t::normal));

	uint32_t num_steps_run = 0;
	uint64_t chain_value = 0;

	while (joblet_t* joblet = chain_tree.try_remove(chain_context))
	{
		step_t* step = static_cast<step_t*>(joblet);
		chain_value = fold(chain_value, step->index);

		if (step->next != nullptr)
			chain_tree.add(chain_context, *step->next, uint32_t(joblet_priority_t::normal));

		++num_steps_run;
	}

	bool success = num_jobs_run == k_num_jobs && num_steps_run == k_num_steps;

	for (uint32_t job_index = 0; job_index < k_num_jobs; ++job_index)
	{
		if (!jobs[job_index].has_run || jobs[job_index].output != job_index * job_index)
			success = false;
	}

	uint64_t expected_chain_value = 0;

	for (uint32_t step_index = 0; step_index < k_num_steps; ++step_index)
		expected_chain_value = fold(expected_chain_value, step_index);

	if (chain_value != expected_chain_value)
		success = false;

	job_context.flush();
	chain_context.flush();

	const tree_stats_t job_stats = job_tree.get_stats();
	const tree_stats_t chain_stats = chain_tree.get_stats();

	if (job_stats.num_total_joblets != 0 || chain_stats.num_total_joblets != 0)
		success = false;

	printf("ran %u of %u jobs and %u of %u steps\n", num_jobs_run, k_num_jobs, num_steps_run, k_num_steps);
	printf("job tree holds %u joblets, chain tree holds %u joblets\n", job_stats.num_total_joblets, chain_stats.num_total_joblets);

	if (!success)
	{
		printf("FAILED\n");
		return 1;
	}

	printf("OK\n");
	return 0;
}
