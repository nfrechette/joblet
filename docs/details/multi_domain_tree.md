# Multi-Domain Tree

Setting `k_topology` to `multi_domain` builds a four-level tree: leaf -> subtree -> domain -> top. Each domain holds 1 to 64 subtrees, and the tree holds 1 to 64 domains, for up to 4096 subtrees and one thread per subtree. The caller defines domains at run time (one per CCX, memory node, or homogeneous core cluster) or passes a subtree count to get domains of 64. The default three-level tree caps subtrees at 64, and additional threads alias existing subtrees.

## Layout

**Subtree indices stay flat.** Each domain owns a contiguous range of subtrees, and the subtree, leaf, and entry arrays match those of a three-level tree. A descent bias, cached leaf, entry index, and the `subtree_index` passed to `initialize(tree, subtree_index)` keep their meanings. The subtree lane of the bias widens to 12 bits and the entry index to 24 bits, which still fit in the packed descent word; `bias_layout_t` derives them from the subtree count.

**Two read-only tables map between flat subtree indices and `(domain, local)` pairs.** One `uint16_t` per subtree stores its domain and local index, and one `uint16_t` per domain stores its first subtree. Both tables sit at the end of the payload, and the tree object holds their pointers on its common read-only cache line. Local operations never read these tables; only cascades, root scans, borrows, spills, and wakes read them.

**Root members keep their names and hold one bit per domain (the top masks).** Each domain node (`joblet_domain_t`) mirrors the root masks of a three-level tree with one bit per subtree in the domain: one work-mask cache line per priority, union and per-priority spilled masks on one line, a free mask, and an idle mask on its own line. A domain with four priorities uses seven cache lines (padded to eight). The domain pointer member in `joblet_tree_t` becomes an empty type in other topologies, so default and single-subtree trees keep their exact layout and machine code.

## Protocol

Each level mirrors the level above it in a three-level tree:

* **Work and free bits** cascade upward when an RMW transitions a mask from 0 to non-zero.
* **Clears** execute an RMW, re-check the child, and restore if non-empty. A clear that empties a domain mask clears the top bit and re-checks the domain mask. A restore after a clear writes both levels unconditionally (see [work_mask_invariant.md](work_mask_invariant.md#unconditional-parent-writes)).
* **A reader that sees an empty domain mask under a set top bit** clears the top bit.
* **Spilled masks** keep the load-guarded protocol of [spill_list.md](spill_list.md#per-subtree-spill-counts-and-masks) at both levels: clearing a top spilled bit re-checks the domain mask with `fetch_or(0)`, and setting a domain bit uses `acquire` so the load guard on the top bit stays sound.
* **Top idle bits** are cleared only by `claim_idle_worker`; `cancel_idle` clears only the domain bit and leaves the top bit set. If `cancel_idle` cleared the top bit and re-checked the domain mask, it would open a window where an add sees no bit for a sleeper in that domain and wakes nobody. When `claim_idle_worker` clears a top bit and finds a set domain bit on its re-check, it restores the top bit and claims that worker itself. GenMC configurations `idle_wake_domains` and `idle_wake_one_domain` verify this protocol.

## Removal and root-scan optimizations

**The local walk delegates any set top bit to the root scan.** In a three-level tree, a root bit for the thread's own subtree over an empty subtree mask is stale, so the walk clears it. In a domain tree, the domain's top bit can represent another subtree in the same domain, and the walk cannot tell the two apart without loading the domain mask. Therefore, the walk reads the subtree mask and top mask per priority and jumps to the root scan when the top mask is non-zero. The scan clears any stale bit for the thread's own subtree and skips draining that subtree at the handed-off priority. As a result, a domain tree adds no loads to a local hit or to a miss with an empty top mask.

**The root scan walks domains in the top mask and subtrees in each domain mask.** It starts at the domain and subtree named by the bias lane; below the initial priority, it starts at the thread's own domain and subtree. Bulk steal keeps its gates.

**Five choices keep the root scan's dependent load chain short.** A steal reads the bias, the lane's domain, the top mask, the domain mask, the domain's first subtree, and the subtree mask, each dependent on the prior load. AMD uProf on Zen+ reported that cost as dispatch stalls rather than cache misses. The five optimizations are:

1. **Cache the last decoded subtree lane and its domain-map entry in the context.** Because a steal sets the lane to its victim, repeated steals from one subtree read the table once. This member is empty in other topologies, and `initialize` resets it when binding to a new tree.
2. **Pad domain nodes to a power-of-2 stride** so `get_domain` uses a shift instead of a multiply (at four priorities, seven cache lines pad to eight).
3. **Force-inline `try_remove_from_domains` into `try_remove_from_root`.** Out of line, its `bool` was a fifth parameter (passed on the stack on Win64), which forced `try_remove_from_root` to open a stack frame.
4. **Try the lane's domain first with cached indices from the context.** Walk order does not change because this domain is already first. **The domain mask address must still depend on the top mask.** Computing it from the context alone allowed speculative loads of the domain mask on mispredicted branches when the top bit was clear; in a one-domain tree, every thread writes that line, which slowed mixed workloads by 6% to 10% at 16 threads. Computing the index from the lowest set bit of the top mask from the lane preserves the data dependency.
5. **Try only the first subtree of that domain in `try_remove_from_root`, and tail-jump to `try_remove_from_domains_slow` for all other cases.** A loop with a call required eight saved registers and a `0x78`-byte frame, adding 1.9 store-to-load interlocks per steal relative to the default tree. The fast path keeps only `this`, the context, the priority, and the top mask in four saved registers with no spills.

Together, these five changes cut steal overhead over the default tree from 21 cycles to 5.3 cycles on Zen+; see [benchmarks/topology.md](../benchmarks/topology.md#zen-domains).

**In masked `try_remove`, the steal mask holds one bit per domain.** Callers build steal tiers from domains, so the mask stays one 64-bit register and keeps Win64 frame rules intact. The thread's own subtree is always drained; other subtrees in the same domain are drained only if the steal mask includes that domain. Higher-priority work outside the mask still takes precedence over lower-priority work inside the mask.

## Other paths

* **Borrow:** a full subtree borrows from other subtrees in its own domain first, then from domains in the top free mask starting one past its own and wrapping.
* **Spill lists:** an unmasked spill pop checks the local subtree first, then walks domains in the top spilled mask. A masked pop checks the local subtree first, then domains in the steal mask.
* **Boost:** the resident walk descends from the top mask to domains to subtrees in entry order. The spilled walk scans the top mask and each domain mask over the two subtree ranges from the cursor, skips empty domains, and clears stale top bits over empty domain masks.
* **Starved removal:** priority selection reads top masks under the steal mask and local domain (a superset of the scope), and both stores then restrict to the steal mask and local subtree.

## Verification and measurements

`joblet/codegen/joblet_codegen_multi_domain.cpp` instantiates the domain tree, and `joblet_codegen_tail_calls` checks its object alongside the other two topologies. `add`, `try_remove`, masked `try_remove`, `try_remove_masked_held`, `drain_local`, and the spill gate stay frameless and end in tail jumps on Win64 at v3 and on AArch64. Default and single-subtree objects stay unchanged function for function.

Unit tests live in `test_joblet_tree_multi_domain.cpp` and run across all nine setting variants. GenMC runs nine configurations of rooted-tree tests rebuilt with `JOBLET_GENMC_MULTI_DOMAIN` set to 1 (one domain per subtree) or 2 (one domain for both).

On Zen+, one domain per CCX reduces `stencil` by 15% to 36% and `random` by 16% to 23%, while adding about 10ns per operation to a single-threaded mixed workload and 1.75ns to a steal; see [benchmarks/topology.md](../benchmarks/topology.md#what-a-level-of-domains-costs-and-saves).
