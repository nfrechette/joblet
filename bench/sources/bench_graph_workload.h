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

// DAG and fork-join topologies, their node types, and their scheduler-agnostic drain loops.
//
// This header names no TBB types. Both joblet and oneTBB queue arms share the same node types
// (dag_joblet_t and fork_joblet_t) and the same loop templates so comparisons measure the same
// traversal. Each loop takes a scheduler policy that supplies try_acquire(), publish(), and
// publish_batch().
//
// Kept separate from bench_utils.h so unrelated benchmarks do not parse the graph generators.
// All functions here are inline or constexpr, so this header needs no translation unit.

#include "bench_utils.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <utility>
#include <vector>

namespace joblet_bench
{
	// Fixed seed per shape so --rounds measures scheduler variance rather than generator variance.
	static constexpr uint32_t k_graph_seed = 0x5eed1234u;

	// Marks a fork-join node with no parent (the tree root).
	static constexpr uint32_t k_no_parent = ~uint32_t(0);

	// Draws a count around mean from a truncated geometric distribution. Each trial continues with
	// probability mean / (mean + 1). Used for UTS branch counts and random DAG extra predecessors.
	//
	// The divisor is mean + 1 so modulo stays valid when mean is zero. k_max_draw caps extreme runs.
	inline uint32_t draw_geometric(uint32_t& random_state, uint32_t mean)
	{
		static constexpr uint32_t k_max_draw = 4096;

		if (mean == 0)
			return 0;

		uint32_t count = 0;
		while ((next_random(random_state) % (mean + 1)) != 0 && count < k_max_draw)
			++count;

		return count;
	}

	// Assigns a deterministic priority from node_index so every reset pass reproduces the same graph.
	// bm_task_graph_overflow stores this value on the node once at setup instead of per-add draws.
	//
	// Uses one xorshift step instead of node_index % k_mix_period so adjacent node indices do not
	// band priorities across layers.
	inline joblet_priority_t node_priority(const priority_mix_t& mix, uint32_t node_index)
	{
		uint32_t state = node_index + k_graph_seed;
		return mix.slots[next_random(state) % k_mix_period];
	}

	//////////////////////////////////////////////////////////////////////////
	// A task graph

	// The four DAG shapes that bm_task_graph sweeps. See docs/benchmarks/task_graph.md for details
	// and why all_to_all runs at half width.
	enum class dag_pattern_t : uint32_t
	{
		independent,
		stencil,
		all_to_all,
		random,
	};

	struct dag_shape_t
	{
		dag_pattern_t pattern;
		uint32_t width;
		uint32_t depth;

		// Used only by dag_pattern_t::random: mean count of extra predecessors from the previous
		// layer beyond the mandatory same-column edge. Stays zero for the other patterns.
		uint32_t extra_in_degree;
	};

	// Every shape has width * depth + 1 = 32769 nodes. all_to_all runs at half width to bound its
	// quadratic edge count; see docs/benchmarks/task_graph.md.
	static constexpr dag_shape_t k_dag_shapes[] =
	{
		{ dag_pattern_t::independent, 128, 256, 0 },
		{ dag_pattern_t::stencil,     128, 256, 0 },
		{ dag_pattern_t::all_to_all,   64, 512, 0 },
		{ dag_pattern_t::random,      128, 256, 3 },
	};

	static constexpr uint32_t k_num_dag_shapes = uint32_t(sizeof(k_dag_shapes) / sizeof(k_dag_shapes[0]));

	// Wide, shallow stencil shape for bm_task_graph_overflow and its oneTBB queue arm. Kept out of
	// k_dag_shapes because its frontier exceeds one subtree and fails bm_task_graph's frontier check.
	static constexpr dag_shape_t k_wide_dag_shape{ dag_pattern_t::stencil, 8192, 4, 0 };

	// Wide-scale versions of all four patterns (32769 nodes each). all_to_all uses 512x64 (8x wider
	// than k_dag_shapes) to bound its quadratic edge count.
	static constexpr dag_shape_t k_wide_dag_shapes[] =
	{
		{ dag_pattern_t::independent, 8192,  4, 0 },
		{ dag_pattern_t::stencil,     8192,  4, 0 },
		{ dag_pattern_t::all_to_all,   512, 64, 0 },
		{ dag_pattern_t::random,      8192,  4, 3 },
	};

	static constexpr uint32_t k_num_wide_dag_shapes = uint32_t(sizeof(k_wide_dag_shapes) / sizeof(k_wide_dag_shapes[0]));

	// Layer-major DAG topology where every edge crosses exactly one layer boundary. This layout
	// guarantees an acyclic graph and bounds the live frontier.
	struct dag_topology_t
	{
		uint32_t num_nodes = 0;      // The sink sits at the last index
		uint32_t sink_index = 0;
		uint32_t num_sources = 0;    // The first num_sources indices are sources

		// Layer width, used to map a node index back to its layer (index / width) for visit-order
		// metrics. Kept separate from num_sources so callers do not assume they always match.
		uint32_t width = 0;

		// Upper bound on nodes ready at once. bm_task_graph checks this against tree capacity.
		uint32_t max_live_nodes = 0;

		std::vector<uint32_t> in_degree;

		// Flattened CSR dependent list: node i has dependents at
		// dependent_indices[first_dependent[i] .. first_dependent[i] + num_dependents[i]).
		std::vector<uint32_t> first_dependent;
		std::vector<uint32_t> num_dependents;
		std::vector<uint32_t> dependent_indices;
	};

	// Builds a deterministic DAG topology from shape with k_graph_seed.
	inline dag_topology_t build_dag_topology(const dag_shape_t& shape)
	{
		const uint32_t width = shape.width;
		const uint32_t depth = shape.depth;
		const uint32_t sink_index = width * depth;
		const uint32_t num_nodes = sink_index + 1;

		dag_topology_t topology;
		topology.num_nodes = num_nodes;
		topology.sink_index = sink_index;
		topology.num_sources = width;
		topology.width = width;
		topology.in_degree.assign(num_nodes, 0);

		// Collect all (predecessor, successor) pairs first, then build in_degree and the CSR
		// dependent list from the same vector so both stay consistent.
		std::vector<std::pair<uint32_t, uint32_t>> edges;

		uint32_t random_state = k_graph_seed;

		// Scratch buffer for distinct random predecessors, reused across nodes. Rejection search is
		// O(1) amortized for the small extra_in_degree values this suite sweeps.
		static constexpr uint32_t k_max_random_extra = 31;
		uint32_t chosen[k_max_random_extra];

		for (uint32_t layer = 0; layer + 1 < depth; ++layer)
		{
			const uint32_t base = layer * width;
			const uint32_t next_base = (layer + 1) * width;

			for (uint32_t column = 0; column < width; ++column)
			{
				const uint32_t successor = next_base + column;

				switch (shape.pattern)
				{
				case dag_pattern_t::independent:
					// One same-column edge per layer. Each source cascades along its own column to the sink,
					// which bounds the frontier to width.
					edges.emplace_back(base + column, successor);
					break;

				case dag_pattern_t::stencil:
					for (uint32_t offset = 0; offset < 3; ++offset)
					{
						const uint32_t predecessor_column = (column + width - 1 + offset) % width;
						edges.emplace_back(base + predecessor_column, successor);
					}
					break;

				case dag_pattern_t::all_to_all:
					for (uint32_t predecessor_column = 0; predecessor_column < width; ++predecessor_column)
						edges.emplace_back(base + predecessor_column, successor);
					break;

				case dag_pattern_t::random:
				{
					// Mandatory same-column edge so every node has a path from a source.
					edges.emplace_back(base + column, successor);

					const uint32_t extra = std::min({ draw_geometric(random_state, shape.extra_in_degree),
						width - 1, k_max_random_extra });

					// Pick distinct predecessors from the previous layer only so the two-layer frontier
					// bound holds.
					uint32_t num_chosen = 0;
					while (num_chosen < extra)
					{
						const uint32_t candidate = next_random(random_state) % width;
						if (candidate == column)
							continue;

						bool duplicate = false;
						for (uint32_t index = 0; index < num_chosen; ++index)
						{
							if (chosen[index] == candidate)
							{
								duplicate = true;
								break;
							}
						}

						if (duplicate)
							continue;

						chosen[num_chosen++] = candidate;
						edges.emplace_back(base + candidate, successor);
					}
					break;
				}
				}
			}
		}

		// Connect every column in the last layer to the sink so sink in-degree equals width.
		const uint32_t last_base = (depth - 1) * width;
		for (uint32_t column = 0; column < width; ++column)
			edges.emplace_back(last_base + column, sink_index);

		for (const std::pair<uint32_t, uint32_t>& edge : edges)
			topology.in_degree[edge.second] += 1;

		// Build the CSR dependent list in three passes: count, prefix sum, and fill.
		topology.num_dependents.assign(num_nodes, 0);
		for (const std::pair<uint32_t, uint32_t>& edge : edges)
			topology.num_dependents[edge.first] += 1;

		topology.first_dependent.assign(num_nodes, 0);
		uint32_t running = 0;
		for (uint32_t index = 0; index < num_nodes; ++index)
		{
			topology.first_dependent[index] = running;
			running += topology.num_dependents[index];
		}

		topology.dependent_indices.assign(running, 0);
		std::vector<uint32_t> cursor = topology.first_dependent;
		for (const std::pair<uint32_t, uint32_t>& edge : edges)
			topology.dependent_indices[cursor[edge.first]++] = edge.second;

		// Every edge crosses one layer boundary, so at most two layers are ready at once.
		// bm_task_graph checks this bound against tree capacity before the run.
		topology.max_live_nodes = 2 * width;

		return topology;
	}

	// Builds a linear chain of length nodes with in-degree 1 after the source. Separate from
	// dag_shape_t because its frontier is one node and it measures hop latency rather than throughput.
	inline dag_topology_t build_chain_topology(uint32_t length)
	{
		dag_topology_t topology;
		topology.num_nodes = length;
		topology.sink_index = length > 0 ? length - 1 : 0;
		topology.num_sources = length > 0 ? 1 : 0;
		topology.width = 1;	// One node per layer, so node index equals layer index

		topology.in_degree.assign(length, 1);
		topology.num_dependents.assign(length, 1);

		if (length > 0)
		{
			topology.in_degree[0] = 0;
			topology.num_dependents[length - 1] = 0;
		}

		topology.first_dependent.assign(length, 0);
		topology.dependent_indices.assign(length > 0 ? length - 1 : 0, 0);

		for (uint32_t index = 0; index + 1 < length; ++index)
		{
			// Each node has one dependent at index + 1, so no prefix sum is needed.
			topology.first_dependent[index] = index;
			topology.dependent_indices[index] = index + 1;
		}

		// At most one node is ready at a time.
		topology.max_live_nodes = 1;

		return topology;
	}

	// Task graph and chain node, sized to one cache line. Derives directly from joblet_t instead of
	// bench_joblet_t so extra fields stay on one line: tail-pad reuse across an over-aligned base is
	// not portable.
	//
	// issued_ns is used only by bm_task_graph_chain and its oneTBB arm to time one hop. It fits in
	// otherwise unused bytes, so it adds no cost to DAG rows.
	struct alignas(k_false_sharing_size) dag_joblet_t : joblet_t
	{
		using dispatch_t = void (*)(dag_joblet_t*);

		dag_joblet_t() : dispatch_fun(&dag_joblet_t::dispatch_thunk) {}

		void dispatch() { dispatch_fun(this); }

		static void dispatch_thunk(dag_joblet_t*)
		{
		}

		// Dispatch function for bm_task_graph_steal_data: performs one read-modify-write per 64-byte
		// line in the column buffer. Writes keep lines Modified in the core cache so a thief pays to
		// fetch them. 64 bytes matches Zen+; on M1 this writes each 128-byte line twice.
		static void dispatch_column_data(dag_joblet_t* node)
		{
			uint64_t* data = node->column_data;
			const uint32_t num_words = node->column_words;

			for (uint32_t word = 0; word < num_words; word += k_column_data_words_per_line)
				data[word] += 1;
		}

		static constexpr uint32_t k_column_data_words_per_line = 64 / sizeof(uint64_t);

		dispatch_t dispatch_fun = nullptr;

		// Seeded to in_degree in the untimed reset pass. The predecessor whose decrement reaches
		// zero publishes this node.
		std::atomic<uint32_t> num_pending_deps{ 0 };

		// Cached slice of topology.dependent_indices so publish touches one cache line instead of two.
		uint32_t first_dependent = 0;
		uint32_t num_dependents = 0;

		int64_t issued_ns = 0;

		// Set once in the untimed reset pass and read on each publish. Only bm_task_graph_overflow
		// sets non-normal values; see node_priority above.
		joblet_priority_t priority = joblet_priority_t::normal;

		// Column buffer for dispatch_column_data in bm_task_graph_steal_data. Placed last so earlier
		// field offsets stay unchanged.
		uint64_t* column_data = nullptr;
		uint32_t column_words = 0;
	};

	static_assert(sizeof(dag_joblet_t) == k_false_sharing_size, "dag_joblet_t should be exactly one line");

	// Calls fn(index) for the nodes that this worker owns in the untimed reset pass. Uses the same
	// stride as source submit, so each worker resets its own columns when width is a multiple of
	// num_threads. In independent, each chain then stays in its owner core cache.
	//
	// A contiguous range per worker placed counters in remote caches and caused layout-sensitive L1
	// prefetcher stalls on Zen+ at 32 threads (see docs/benchmark_zen_plus.md). Each node fills one
	// cache line, so strided access causes no cache line contention between workers.
	template<typename fn_t>
	inline void for_each_reset_node(const dag_topology_t& topology, uint32_t thread_index, uint32_t num_threads, fn_t fn)
	{
		for (uint32_t index = thread_index; index < topology.num_nodes; index += num_threads)
			fn(index);
	}

	// Resets num_pending_deps for DAG rows that keep normal priority. Relaxed store: release_round's
	// release fetch_add and wait_for_round's acquire load publish these writes to the timed round.
	inline void reset_pending_deps(dag_joblet_t* nodes, const dag_topology_t& topology, uint32_t thread_index, uint32_t num_threads)
	{
		for_each_reset_node(topology, thread_index, num_threads, [&](uint32_t index)
			{
				nodes[index].num_pending_deps.store(topology.in_degree[index], std::memory_order_relaxed);
			});
	}

	//////////////////////////////////////////////////////////////////////////
	// A fork join tree

	// Caps the geometric child draw per node, as in UTS.
	static constexpr uint32_t k_max_branching = 16;

	// Fixed root child count. Non-root nodes in an unbalanced tree may draw zero children, but a
	// zero draw at the root would collapse the whole tree to one node.
	static constexpr uint32_t k_fork_root_branching = 16;

	// Hard depth cap for unbalanced trees. Nodes at this depth become leaves so the tree stays
	// bounded by construction instead of chance.
	static constexpr uint32_t k_max_fork_depth = 32;

	struct fork_topology_t
	{
		uint32_t num_nodes = 0;
		uint32_t num_leaves = 0;

		// Frontier bound. bm_fork_join does not use LIFO order, so the live set can approach the
		// leaf count rather than tree depth.
		uint32_t max_live_nodes = 0;

		// Coefficient of variation of node counts across root subtrees. Reported beside thread_cv so
		// readers can confirm the input tree is unbalanced even when work steal balances thread_cv.
		double root_subtree_cv = 0.0;

		std::vector<uint32_t> parent;        // k_no_parent at index 0 (the root)
		std::vector<uint32_t> first_child;
		std::vector<uint32_t> num_children;
	};

	// Nodes per worker so total tree size scales with thread count. Shared here so joblet and oneTBB
	// fork-join arms always build the same tree size.
	static constexpr uint32_t k_fork_nodes_per_thread = 4096;

	// Builds a deterministic tree of at most num_nodes nodes: balanced k-ary if is_balanced, or
	// UTS-style unbalanced otherwise.
	inline fork_topology_t build_fork_topology(bool is_balanced, uint32_t branching, uint32_t num_nodes)
	{
		fork_topology_t topology;

		if (is_balanced)
		{
			topology.num_nodes = num_nodes;
			topology.parent.assign(num_nodes, k_no_parent);
			topology.first_child.assign(num_nodes, 0);
			topology.num_children.assign(num_nodes, 0);

			// Complete k-ary tree in heap order: node i has children at i * branching + 1, so no
			// queue is needed.
			for (uint32_t index = 0; index < num_nodes; ++index)
			{
				const uint64_t first_child = (uint64_t(index) * branching) + 1;

				if (first_child >= num_nodes)
					continue;

				const uint32_t num_children = uint32_t(std::min<uint64_t>(branching, num_nodes - first_child));

				topology.first_child[index] = uint32_t(first_child);
				topology.num_children[index] = num_children;

				for (uint32_t child = 0; child < num_children; ++child)
					topology.parent[uint32_t(first_child) + child] = index;
			}
		}
		else
		{
			// Depth-first build with an explicit stack, as in UTS. Non-root nodes may draw zero
			// children so the tree stays unbalanced instead of a deep chain. k_max_fork_depth stops
			// long single-child chains.
			topology.parent.assign(num_nodes, k_no_parent);
			topology.first_child.assign(num_nodes, 0);
			topology.num_children.assign(num_nodes, 0);

			// Node depth, used only to enforce k_max_fork_depth and not stored on fork_topology_t.
			std::vector<uint32_t> depth(num_nodes, 0);

			uint32_t random_state = k_graph_seed;
			std::vector<uint32_t> stack;
			stack.push_back(0);

			uint32_t next_index = 1;

			while (!stack.empty() && next_index < num_nodes)
			{
				const uint32_t node = stack.back();
				stack.pop_back();

				uint32_t desired;
				if (node == 0)
					desired = k_fork_root_branching;
				else if (depth[node] >= k_max_fork_depth)
					desired = 0;
				else
					desired = std::min(draw_geometric(random_state, branching), k_max_branching);

				const uint32_t remaining = num_nodes - next_index;
				const uint32_t num_children = std::min(desired, remaining);

				topology.first_child[node] = next_index;
				topology.num_children[node] = num_children;

				for (uint32_t child = 0; child < num_children; ++child)
				{
					topology.parent[next_index] = node;
					depth[next_index] = depth[node] + 1;
					stack.push_back(next_index);
					++next_index;
				}
			}

			// Trim vectors to next_index if the draws finish before num_nodes so no uninitialized
			// nodes stay in the topology.
			topology.num_nodes = next_index;
			topology.parent.resize(next_index);
			topology.first_child.resize(next_index);
			topology.num_children.resize(next_index);
		}

		uint32_t num_leaves = 0;
		for (uint32_t index = 0; index < topology.num_nodes; ++index)
		{
			if (topology.num_children[index] == 0)
				++num_leaves;
		}

		topology.num_leaves = num_leaves;
		topology.max_live_nodes = num_leaves;

		// Compute root subtree sizes in one reverse pass. Every child has a higher index than its
		// parent in both shapes, so no recursion is needed.
		std::vector<uint32_t> subtree_size(topology.num_nodes, 1);
		for (uint32_t index = topology.num_nodes; index-- > 1; )
			subtree_size[topology.parent[index]] += subtree_size[index];

		const uint32_t num_root_children = topology.num_children[0];
		if (num_root_children != 0)
		{
			std::vector<uint64_t> sizes(num_root_children);
			for (uint32_t child = 0; child < num_root_children; ++child)
				sizes[child] = subtree_size[topology.first_child[0] + child];

			topology.root_subtree_cv = coefficient_of_variation(sizes.data(), num_root_children);
		}

		return topology;
	}

	// Phase of the next dispatch on a fork-join node.
	static constexpr uint8_t k_fork_phase = 0;
	static constexpr uint8_t k_join_phase = 1;

	// Fork-join node, sized to one cache line. Derives directly from joblet_t for the same layout
	// reason as dag_joblet_t.
	struct alignas(k_false_sharing_size) fork_joblet_t : joblet_t
	{
		using dispatch_t = void (*)(fork_joblet_t*);

		fork_joblet_t() : dispatch_fun(&fork_joblet_t::dispatch_thunk) {}

		void dispatch() { dispatch_fun(this); }

		static void dispatch_thunk(fork_joblet_t*)
		{
		}

		// Dispatch function for bm_fork_join_steal_data: performs one read-modify-write per 64-byte
		// line in the node's range during the fork phase only. Children split the parent's range,
		// like quicksort, so a child writes lines that its parent just wrote.
		static void dispatch_range_data(fork_joblet_t* node)
		{
			if (node->phase != k_fork_phase)
				return;

			uint64_t* data = node->range_data;
			const uint32_t num_words = node->range_words;

			for (uint32_t word = 0; word < num_words; word += k_range_data_words_per_line)
				data[word] += 1;
		}

		static constexpr uint32_t k_range_data_words_per_line = 64 / sizeof(uint64_t);

		dispatch_t dispatch_fun = nullptr;

		// Seeded to num_children before the first child publish. The child whose decrement reaches
		// zero publishes the parent again for its join phase.
		std::atomic<uint32_t> num_pending_children{ 0 };

		uint32_t parent = k_no_parent;
		uint32_t first_child = 0;
		uint32_t num_children = 0;

		// Plain byte: one thread owns the node in each phase, writes phase before child publish, and
		// the scheduler release-acquire handoff orders it before the join dispatch.
		uint8_t phase = k_fork_phase;

		// Array range for dispatch_range_data in bm_fork_join_steal_data. Placed last so earlier
		// field offsets stay unchanged.
		uint64_t* range_data = nullptr;
		uint32_t range_words = 0;
	};

	static_assert(sizeof(fork_joblet_t) == k_false_sharing_size, "fork_joblet_t should be exactly one line");

	//////////////////////////////////////////////////////////////////////////
	// Drain loops, templated on the scheduler policy
	//
	// Each loop calls Policy for acquire and publish so joblet and oneTBB queue arms execute the
	// same traversal code. A Policy supplies:
	//
	//   joblet_t* try_acquire();
	//   void publish(joblet_t& joblet, joblet_priority_t priority);
	//   void publish_batch(joblet_t* const* joblets, uint32_t count, joblet_priority_t priority);
	//
	// Policies without native batch add loop over single adds, which serves as the control for
	// joblet_tree_t's batch add. Watchdog deadlines pass in as plain time_point values so this
	// header does not depend on worker_team_t.
	static constexpr uint32_t k_watchdog_check_interval = 4096;

	// Scheduler policy that wraps tree_type::try_remove and add. Templated on tree_type so
	// domain-tree rows reuse the same drain loops.
	template<class tree_type>
	struct basic_joblet_scheduler_t
	{
		tree_type& tree;
		typename tree_type::thread_context_t& context;

		joblet_t* try_acquire() { return tree.try_remove(context); }
		void publish(joblet_t& joblet, joblet_priority_t priority) { tree.add(context, joblet, uint32_t(priority)); }

		void publish_batch(joblet_t* const* joblets, uint32_t count, joblet_priority_t priority)
		{
			tree.add(context, joblets, count, uint32_t(priority));
		}
	};

	using joblet_scheduler_t = basic_joblet_scheduler_t<tree_t>;

	// Maximum batch size passed to publish_batch. Matches k_fork_root_branching, the widest fan-out.
	static constexpr uint32_t k_max_publish_batch = k_fork_root_branching;

	// Distribution of how many successors one dispatch publishes together.
	//
	// Measures batch-add opportunity: a DAG has mean group size 1, so only groups of size 2 or more
	// can merge into one batch add. Allocated one per worker and merged after the round to avoid
	// cache line contention on every dispatch.
	//
	// Bucket index equals exact group size up to k_num_buckets; wider groups land in the overflow
	// bucket at index k_num_buckets.
	class alignas(k_false_sharing_size) publish_group_histogram_t
	{
	public:
		static constexpr uint32_t k_num_buckets = 128;

		// Reference batch cap for report() output. Large batches delay visibility to idle threads until
		// the full batch publishes; docs/details/batch_add.md explains why the library omits a cap.
		static constexpr uint32_t k_batch_cap = 4;

		// Updates one bucket only on the hot path. Extra totals here cost 3% on narrow DAG shapes,
		// so report() derives totals and maxima from the buckets outside the timed loop.
		void add(uint32_t group_size)
		{
			const uint32_t bucket = group_size < k_num_buckets ? group_size : k_num_buckets;

			m_buckets[bucket]++;
		}

		void merge(const publish_group_histogram_t& other)
		{
			for (uint32_t index = 0; index <= k_num_buckets; ++index)
				m_buckets[index] += other.m_buckets[index];
		}

		// Total publishes across all groups. Overflow entries count at k_num_buckets.
		uint64_t num_publishes() const
		{
			uint64_t num_publishes = 0;
			for (uint32_t index = 1; index <= k_num_buckets; ++index)
				num_publishes += uint64_t(index) * m_buckets[index];

			return num_publishes;
		}

		// Total dispatches that published at least one successor.
		uint64_t num_groups() const
		{
			uint64_t num_groups = 0;
			for (uint32_t index = 0; index <= k_num_buckets; ++index)
				num_groups += m_buckets[index];

			return num_groups;
		}

		// Widest recorded group, capped at k_num_buckets.
		uint32_t max_group_size() const
		{
			for (uint32_t index = k_num_buckets + 1; index-- > 0; )
			{
				if (m_buckets[index] != 0)
					return index;
			}

			return 0;
		}

		// Share of publishes in groups of two or more (the share that a batch add can merge).
		double batched_fraction() const
		{
			const uint64_t num_publishes = this->num_publishes();
			if (num_publishes == 0)
				return 0.0;

			uint64_t num_batchable = 0;
			for (uint32_t index = 2; index <= k_num_buckets; ++index)
				num_batchable += uint64_t(index) * m_buckets[index];

			return double(num_batchable) / double(num_publishes);
		}

		// Ratio of batch-add atomics to single-add atomics for batch cap cap (0 means uncapped).
		// Single and batch adds each use two atomics, so the ratio reduces to num_batches / num_publishes.
		double atomic_fraction(uint32_t cap) const
		{
			const uint64_t num_publishes = this->num_publishes();
			if (num_publishes == 0)
				return 0.0;

			uint64_t num_batches = 0;
			for (uint32_t index = 1; index <= k_num_buckets; ++index)
			{
				const uint32_t group_size = index;
				const uint32_t num_batches_per_group = cap != 0 ? ((group_size + cap - 1) / cap) : 1;
				num_batches += uint64_t(num_batches_per_group) * m_buckets[index];
			}

			return double(num_batches) / double(num_publishes);
		}

		void report(benchmark::State& state) const
		{
			const uint64_t num_groups = this->num_groups();
			const uint64_t num_publishes = this->num_publishes();

			state.counters["pub_groups"] = double(num_groups);
			state.counters["pub_per_group"] = num_groups != 0 ? double(num_publishes) / double(num_groups) : 0.0;
			state.counters["pub_batched_pct"] = batched_fraction() * 100.0;
			state.counters["pub_max_group"] = double(max_group_size());
			state.counters["pub_atomics_cap4_pct"] = atomic_fraction(k_batch_cap) * 100.0;
			state.counters["pub_atomics_pct"] = atomic_fraction(0) * 100.0;
		}

	private:
		// Index k_num_buckets is the overflow bucket. Index 0 stays unused because dispatches that
		// publish nothing record no group.
		uint64_t m_buckets[k_num_buckets + 1] = {};
	};

	// Tracks consecutive layer transitions on one thread to compare scheduler visit order.
	//
	// Exists to explain the single-thread stencil versus random difference against a FIFO queue:
	// FIFO sweeps a layer breadth-first (high same_layer), while joblet's allocation hint follows
	// newly published successors depth-first (high next_layer). Placed on its own cache line per
	// thread to avoid cache line contention.
	struct alignas(k_false_sharing_size) visit_order_t
	{
		uint64_t num_steps = 0;
		uint64_t num_same_layer = 0;
		uint64_t num_next_layer = 0;
		uint64_t sum_layer_stride = 0;
	};

	// Sums transition counts across threads before ratio division so every dispatch has equal weight.
	inline void report_visit_order(benchmark::State& state, const std::vector<visit_order_t>& order_by_thread)
	{
		uint64_t steps = 0;
		uint64_t same_layer = 0;
		uint64_t next_layer = 0;
		uint64_t stride = 0;

		for (const visit_order_t& order : order_by_thread)
		{
			steps += order.num_steps;
			same_layer += order.num_same_layer;
			next_layer += order.num_next_layer;
			stride += order.sum_layer_stride;
		}

		if (steps == 0)
			return;

		state.counters["same_layer_pct"] = (100.0 * double(same_layer)) / double(steps);
		state.counters["next_layer_pct"] = (100.0 * double(next_layer)) / double(steps);
		state.counters["mean_layer_stride"] = double(stride) / double(steps);
	}

	// Shared DAG drain loop for bm_task_graph and its oneTBB queue arms. bm_task_graph_overflow
	// keeps a separate loop because it samples tree.get_stats().
	//
	// Spins on empty try_acquire() until done or watchdog because empty polls are expected between
	// layers. out_num_missed counts empty acquire attempts so callers can separate idle stalls from
	// dispatch cost. has_payload selects payload dispatch via spin_job.
	template<bool use_batch_publish = false, bool track_visit_order = false, bool has_payload = false, typename Policy>
	void run_dag_traversal(Policy& policy, dag_joblet_t* nodes, const dag_topology_t& topology, uint32_t weight,
		std::atomic<bool>& done, std::atomic<bool>& timed_out, publish_group_histogram_t& groups,
		bench_clock_t::time_point watchdog, uint64_t& out_num_ops, uint64_t& out_num_missed,
		[[maybe_unused]] visit_order_t* order = nullptr)
	{
		uint64_t num_ops = 0;
		uint64_t num_missed = 0;

		// State for track_visit_order; dropped by the compiler when track_visit_order is false.
		[[maybe_unused]] uint32_t previous_index = 0;
		[[maybe_unused]] bool has_previous = false;

		// Resets on every hit so active workers do not pay for watchdog clock reads.
		uint32_t num_misses_since_hit = 0;

		while (!done.load(std::memory_order_relaxed))	// Relaxed: worker_team_t barrier orders all data writes
		{
			joblet_t* removed = policy.try_acquire();

			if (removed == nullptr) [[unlikely]]
			{
				cpu_relax();
				++num_missed;

				if (++num_misses_since_hit >= k_watchdog_check_interval)
				{
					num_misses_since_hit = 0;
					if (bench_clock_t::now() >= watchdog)
					{
						timed_out.store(true, std::memory_order_relaxed);	// Relaxed: barrier orders visibility
						done.store(true, std::memory_order_relaxed);	// Tell other workers to exit
						break;
					}
				}
				continue;
			}

			num_misses_since_hit = 0;
			dag_joblet_t& node = *to_bench_joblet<dag_joblet_t>(removed);
			const uint32_t index = uint32_t(&node - nodes);

			// Runs before dispatch so the sink records its arrival step. Kept behind if constexpr
			// because integer division is too slow for timed paths.
			if constexpr (track_visit_order)
			{
				if (has_previous)
				{
					const uint32_t layer = index / topology.width;
					const uint32_t previous_layer = previous_index / topology.width;

					++order->num_steps;

					if (layer == previous_layer)
						++order->num_same_layer;
					else if (layer == previous_layer + 1)
						++order->num_next_layer;

					order->sum_layer_stride += layer >= previous_layer ? (layer - previous_layer) : (previous_layer - layer);
				}

				previous_index = index;
				has_previous = true;
			}

			node.dispatch();
			spin_job<has_payload>(weight);

			// Successors that this dispatch made ready.
			uint32_t num_published = 0;

			// Buffer for use_batch_publish. Ready successors are known only after all decrements
			// finish, so the batched arm buffers them and flushes on full buffer or priority change.
			// Unlike single adds, this delays the first publish until the decrement loop ends.
			[[maybe_unused]] joblet_t* ready[k_max_publish_batch];
			[[maybe_unused]] uint32_t num_ready = 0;
			[[maybe_unused]] joblet_priority_t ready_priority = joblet_priority_t::normal;

			for (uint32_t offset = 0; offset < node.num_dependents; ++offset)
			{
				dag_joblet_t& dependent = nodes[topology.dependent_indices[node.first_dependent + offset]];

				// Acquire-release: release publishes this predecessor's writes; acquire sees all
				// prior predecessors' writes before the last thread publishes the successor.
				if (dependent.num_pending_deps.fetch_sub(1, std::memory_order_acq_rel) == 1)
				{
					if constexpr (use_batch_publish)
					{
						if (num_ready != 0 && (num_ready == k_max_publish_batch || dependent.priority != ready_priority))
						{
							policy.publish_batch(ready, num_ready, ready_priority);
							num_ready = 0;
						}

						ready_priority = dependent.priority;
						ready[num_ready] = &dependent;
						++num_ready;
					}
					else
					{
						policy.publish(dependent, dependent.priority);
					}

					++num_published;
				}
			}

			if constexpr (use_batch_publish)
			{
				if (num_ready != 0)
					policy.publish_batch(ready, num_ready, ready_priority);
			}

			// Dispatches that publish nothing (including the sink) record no group.
			if (num_published != 0)
				groups.add(num_published);

			++num_ops;

			if (index == topology.sink_index) [[unlikely]]
			{
				done.store(true, std::memory_order_relaxed);	// Relaxed: worker_team_t barrier orders all data writes
				break;
			}
		}

		// Flush local totals once per window to avoid cache line contention on the hot path.
		out_num_ops += num_ops;
		out_num_missed += num_missed;
	}

	// Drain loop for bm_task_graph_chain and its oneTBB queue arm. Each non-terminal node has one
	// dependent, so no fetch_sub is needed.
	template<typename Policy>
	void run_chain_traversal(Policy& policy, dag_joblet_t* nodes, const dag_topology_t& topology, uint32_t weight,
		std::atomic<bool>& done, std::atomic<bool>& timed_out, latency_histogram_t& histogram,
		bench_clock_t::time_point watchdog, uint64_t& out_num_ops)
	{
		uint64_t num_ops = 0;
		uint32_t num_misses = 0;

		while (!done.load(std::memory_order_relaxed))	// Relaxed: worker_team_t barrier orders all data writes
		{
			joblet_t* removed = policy.try_acquire();

			if (removed == nullptr) [[unlikely]]
			{
				cpu_relax();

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

			num_misses = 0;
			dag_joblet_t& node = *to_bench_joblet<dag_joblet_t>(removed);
			const uint32_t index = uint32_t(&node - nodes);

			node.dispatch();

			// Times one hop directly because a hop takes hundreds of nanoseconds. issued_ns needs no
			// atomic: the producer writes it before publish (release) and the consumer reads it after
			// try_acquire (acquire).
			const int64_t dispatched_ns = now_ns();
			histogram.add(double(dispatched_ns - node.issued_ns));

			spin(weight);

			++num_ops;

			if (index == topology.sink_index) [[unlikely]]
			{
				done.store(true, std::memory_order_relaxed);
				break;
			}

			dag_joblet_t& successor = nodes[topology.dependent_indices[node.first_dependent]];

			// Stamp immediately before publish so the measured hop includes publish cost.
			successor.issued_ns = now_ns();
			policy.publish(successor, joblet_priority_t::normal);
		}

		out_num_ops += num_ops;
	}

	// Drain loop for bm_fork_join and its oneTBB queue arm over one shared node array.
	//
	// Internal nodes fork on their first dispatch and join on their second. Leaves have no children
	// and fall directly into the join phase on their first dispatch.
	template<bool use_batch_publish = false, typename Policy>
	void run_fork_join_traversal(Policy& policy, fork_joblet_t* nodes, uint32_t weight, std::atomic<bool>& done,
		std::atomic<bool>& timed_out, publish_group_histogram_t& groups, bench_clock_t::time_point watchdog,
		uint64_t& out_num_ops)
	{
		uint64_t num_ops = 0;
		uint32_t num_misses = 0;

		while (!done.load(std::memory_order_relaxed))	// Relaxed: worker_team_t barrier orders all data writes
		{
			joblet_t* removed = policy.try_acquire();

			if (removed == nullptr) [[unlikely]]
			{
				cpu_relax();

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

			num_misses = 0;
			fork_joblet_t& node = *to_bench_joblet<fork_joblet_t>(removed);

			node.dispatch();

			if (node.phase == k_fork_phase && node.num_children != 0)
			{
				node.phase = k_join_phase;

				// Relaxed store: runs before any child publish, whose release orders this store
				// before any child decrement.
				node.num_pending_children.store(node.num_children, std::memory_order_relaxed);

				// Child count is known up front, so the batched arm publishes all children in one
				// call. Template parameter keeps the unbatched path unchanged.
				if constexpr (use_batch_publish)
				{
					assert(node.num_children <= k_max_publish_batch);

					joblet_t* children[k_max_publish_batch];

					for (uint32_t offset = 0; offset < node.num_children; ++offset)
						children[offset] = &nodes[node.first_child + offset];

					policy.publish_batch(children, node.num_children, joblet_priority_t::normal);
				}
				else
				{
					for (uint32_t offset = 0; offset < node.num_children; ++offset)
						policy.publish(nodes[node.first_child + offset], joblet_priority_t::normal);
				}

				groups.add(node.num_children);

				++num_ops;
				continue;
			}

			// Join phase (leaves reach this on their first dispatch). Runs once per node so weight
			// represents the same per-node work as in run_dag_traversal.
			spin(weight);

			if (node.parent == k_no_parent)
			{
				// The single root's join finishes the traversal. Relaxed store suffices because
				// worker_team_t's barrier orders all prior writes.
				done.store(true, std::memory_order_relaxed);

				++num_ops;
				continue;
			}

			fork_joblet_t& parent = nodes[node.parent];

			// Acquire-release: release publishes this child subtree's writes; acquire sees all
			// sibling writes before the last child publishes the parent.
			if (parent.num_pending_children.fetch_sub(1, std::memory_order_acq_rel) == 1)
			{
				// Record single-parent publish as group size 1 so batch ratios include joins.
				policy.publish(parent, joblet_priority_t::normal);
				groups.add(1);
			}

			++num_ops;
		}

		out_num_ops += num_ops;
	}
}
