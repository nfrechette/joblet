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

// Dispatch work through a virtual function.
//
// This example mirrors function_pointer_dispatch, but invokes jobs through a vtable. Polymorphic
// jobs of different types and sizes can share one tree without a separate function pointer in
// joblet_t. A type with a vtable already stores its dispatch table, so joblet_t avoids duplicate
// overhead.

#include <joblet/joblet_tree.h>

#include <bit>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <vector>

using namespace joblet;

using tree_t = joblet_tree_t<4>;
using thread_context_t = tree_t::thread_context_t;

namespace
{
	// Common base for all jobs in this tree. Derives from joblet_t and adds virtual dispatch.
	struct job_t : joblet_t
	{
		virtual ~job_t() = default;

		virtual void execute() = 0;

		bool has_run = false;
	};

	// Concrete job types with different payloads. The tree stores only joblet_t* and stays agnostic.
	struct sum_range_job_t final : job_t
	{
		uint32_t first = 0;
		uint32_t last = 0;
		uint64_t sum = 0;

		void execute() override
		{
			for (uint32_t value = first; value < last; ++value)
				sum += value;

			has_run = true;
		}
	};

	struct count_bits_job_t final : job_t
	{
		uint64_t value = 0;
		uint32_t num_bits = 0;

		void execute() override
		{
			num_bits = static_cast<uint32_t>(std::popcount(value));
			has_run = true;
		}
	};

	struct fill_buffer_job_t final : job_t
	{
		uint8_t buffer[64] = {};
		uint8_t pattern = 0;

		void execute() override
		{
			for (uint8_t& entry : buffer)
				entry = pattern;

			has_run = true;
		}
	};
}

int main()
{
	tree_t tree(1);

	if (!tree.is_valid())
	{
		printf("failed to build the tree\n");
		return 1;
	}

	thread_context_t context;

	if (!context.initialize(tree))
	{
		printf("failed to register the thread with the tree\n");
		return 1;
	}

	// Heap allocation via unique_ptr lets heterogeneous job types live in one container and keeps
	// each job address stable when the vector grows.
	std::vector<std::unique_ptr<job_t>> jobs;

	for (uint32_t job_index = 0; job_index < 16; ++job_index)
	{
		auto job = std::make_unique<sum_range_job_t>();
		job->first = job_index * 100;
		job->last = job->first + 100;
		jobs.push_back(std::move(job));
	}

	for (uint32_t job_index = 0; job_index < 16; ++job_index)
	{
		auto job = std::make_unique<count_bits_job_t>();
		job->value = 0x0123456789ABCDEFULL >> job_index;
		jobs.push_back(std::move(job));
	}

	for (uint32_t job_index = 0; job_index < 16; ++job_index)
	{
		auto job = std::make_unique<fill_buffer_job_t>();
		job->pattern = static_cast<uint8_t>(job_index);
		jobs.push_back(std::move(job));
	}

	for (std::unique_ptr<job_t>& job : jobs)
		tree.add(context, *job, uint32_t(joblet_priority_t::normal));

	// Use static_cast because joblet_t is not polymorphic. This cast is valid only when every joblet
	// in the tree derives from job_t. If you mix unrelated base types, use k_joblet_tags or a caller
	// tag instead.
	uint32_t num_dispatched = 0;

	while (joblet_t* joblet = tree.try_remove(context))
	{
		static_cast<job_t*>(joblet)->execute();
		++num_dispatched;
	}

	bool success = num_dispatched == jobs.size();

	for (const std::unique_ptr<job_t>& job : jobs)
	{
		if (!job->has_run)
			success = false;
	}

	printf("dispatched %u jobs of three types through one virtual call\n", num_dispatched);
	printf("a job_t costs %zu bytes, of which joblet_t is %zu and the vtable pointer is %zu\n",
		sizeof(sum_range_job_t), sizeof(joblet_t), sizeof(void*));

	// Return cached free entries to the tree before the tree destructor runs.
	context.flush();

	if (!success)
	{
		printf("FAILED\n");
		return 1;
	}

	printf("OK\n");
	return 0;
}
