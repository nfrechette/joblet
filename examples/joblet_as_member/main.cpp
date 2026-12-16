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

// Store joblet_t as a data member instead of a base class.
//
// Composition gives two advantages over inheritance:
//
//   - Your type keeps its layout and base classes unchanged.
//   - One object can hold multiple joblet_t handles, one for each independent phase or role.
//
// The trade-off is that removal must recover the parent object with offsetof instead of static_cast.

#include <joblet/joblet_tree.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <vector>

using namespace joblet;

using tree_t = joblet_tree_t<4>;
using thread_context_t = tree_t::thread_context_t;

namespace
{
	// Public non-virtual members keep particle_batch_t standard layout so offsetof is well defined.
	struct particle_batch_t
	{
		joblet_t simulate_handle;
		joblet_t upload_handle;

		uint32_t batch_index = 0;
		uint32_t num_simulated = 0;
		bool is_uploaded = false;
	};

	// Subtract the member offset to recover the parent pointer. Because joblet_t carries no member
	// identifier, each phase below drains only one handle type at a time.
	particle_batch_t* from_simulate_handle(joblet_t* joblet)
	{
		std::byte* address = reinterpret_cast<std::byte*>(joblet) - offsetof(particle_batch_t, simulate_handle);
		return reinterpret_cast<particle_batch_t*>(address);
	}

	particle_batch_t* from_upload_handle(joblet_t* joblet)
	{
		std::byte* address = reinterpret_cast<std::byte*>(joblet) - offsetof(particle_batch_t, upload_handle);
		return reinterpret_cast<particle_batch_t*>(address);
	}
}

int main()
{
	constexpr uint32_t k_num_batches = 256;
	constexpr uint32_t k_num_particles_per_batch = 1024;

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

	std::vector<particle_batch_t> batches(k_num_batches);

	for (uint32_t batch_index = 0; batch_index < k_num_batches; ++batch_index)
		batches[batch_index].batch_index = batch_index;

	// Phase 1: schedule and drain only simulate_handle.
	for (particle_batch_t& batch : batches)
		tree.add(context, batch.simulate_handle, uint32_t(joblet_priority_t::normal));

	uint32_t num_simulate_jobs = 0;

	while (joblet_t* joblet = tree.try_remove(context))
	{
		particle_batch_t* batch = from_simulate_handle(joblet);
		batch->num_simulated = k_num_particles_per_batch;

		++num_simulate_jobs;
	}

	// Phase 2: reuse the same objects through upload_handle. If two phases run at the same time, use
	// k_joblet_tags or a caller field to identify which handle try_remove returned.
	for (particle_batch_t& batch : batches)
		tree.add(context, batch.upload_handle, uint32_t(joblet_priority_t::normal));

	uint32_t num_upload_jobs = 0;

	while (joblet_t* joblet = tree.try_remove(context))
	{
		particle_batch_t* batch = from_upload_handle(joblet);
		batch->is_uploaded = true;

		++num_upload_jobs;
	}

	bool success = num_simulate_jobs == k_num_batches && num_upload_jobs == k_num_batches;

	for (const particle_batch_t& batch : batches)
	{
		if (batch.num_simulated != k_num_particles_per_batch || !batch.is_uploaded)
			success = false;
	}

	printf("ran %u simulate jobs and %u upload jobs over %u batches\n",
		num_simulate_jobs, num_upload_jobs, k_num_batches);
	printf("the upload handle sits %zu bytes into a batch, and a removal steps back over that\n",
		offsetof(particle_batch_t, upload_handle));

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
