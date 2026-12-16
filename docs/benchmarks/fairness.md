# Benchmarks: fairness

This document measures whether a scheduler serves every work item in a resident population, and how evenly it distributes service. It tests Work Contracts' method, a single-leaf population, single-thread ownership, masked steals, and work items with memory buffers. Each question has one subsection per machine and one subsection that compares both machines. Joblet does not promise fairness across priority levels; see [A mixed workload anti scales](priorities.md#a-mixed-workload-anti-scales).

[benchmark.md](../benchmark.md) explains how to read a cell. The platform documents describe [the M1 Max](../benchmark_m1_max.md#the-machine) and [Zen+](../benchmark_zen_plus.md#the-machine). **Do not compare a number in one machine's subsection with a number in the other's.**

| question | M1 Max | Zen+ |
|---|---|---|
| [Fairness](#fairness) | [zero coverage failure on every joblet row](#m1-max-fairness) | [same; the shared queue fails at 32 threads](#zen-fairness) |
| [Fairness when the population fits in one leaf](#fairness-when-the-population-fits-in-one-leaf) | [one leaf costs nothing](#m1-max-one-leaf) | [same](#zen-one-leaf) |
| [Fairness and who owns the population](#fairness-and-who-owns-the-population) | [the partition never heals, as predicted](#m1-max-ownership) | [same, and no round starves](#zen-ownership) |

## Fairness

**Result: coverage failure is zero on every joblet row on both machines, and spread across joblets equals spread across threads.** On both machines, oneTBB's task scheduler starves a resident population, and the shared queue stays fair only while threads can make progress.

This test uses Work Contracts' method: a fixed population where each worker immediately adds back every item it removes so the structure never drains. Over a fixed wall-clock window, the test reports the coefficient of variation across work items (`task_cv`) and across threads (`thread_cv`). The `inflight` parameter sets how many items a thread holds out before it adds the oldest item back. Table ranges show the spread across thread counts. **The command names two keys so the TBB task arm fits in the same table**: TBB tasks do not return handles to the caller, so the task arm has no `inflight` axis, pivots on `threads`, and aligns with `inflight` 1. Its counters exclude each task's initial seed run. The marked Work Contracts row reports `wc_ref`'s own `Task cv` and `Thread cv` columns from the [How it scales](scaling.md#how-it-scales) run.

**At one thread and `inflight` 1, the tree is nearly uniform.** The descent bias advances one slot past the last removal, so N removals visit all N joblets once before any joblet runs twice. **The allocation hint and the descent bias stay one slot apart, which prevents starvation.** Allocation starts at the entry just released (like a LIFO free list), while descent skips that slot and moves forward.

**Above one thread, `task_cv` equals `thread_cv`, so the spread comes from thread imbalance rather than starvation.** Each thread sweeps its own subtree evenly. Uneven throughput across threads rescales directly into spread across joblets.

**A single FIFO queue is the fair baseline** because it enforces global order. A per-thread queue loses that order for the same reason as joblet: a thread re-runs the work it just pushed.

**oneTBB's task scheduler starves this workload.** Each worker pushes a task that schedules itself again onto the tail of its own deque and pops from that same tail. It runs one task forever while the rest wait at the head: 99.90% coverage failure means 8184 of 8192 tasks never run, with one live task per thread. TBB targets transient fork-join tasks that complete, not a permanent resident population.

**Work Contracts achieves uniformity with a per-node selection counter**, which causes the "root node is always dirty" trade-off noted in the README's prior art section. Its row comes from its own driver, so methods are not strictly identical. **All rows here test a static population**, not a workload where the ready set turns over.

### M1 Max: fairness
<!-- machine: benchmark_m1_max.md -->

| | task_cv | thread_cv | coverage failure |
|---|---|---|---|
| joblet, inflight 1 | **< 0.0001 to 0.0126** | same as task_cv | **0%** |
| joblet, inflight 64 | **< 0.0001 to 0.0153** | same as task_cv | **0%** |
| tbb, one shared queue | **< 0.0001 to 0.0019** | < 0.011 | **0%** |
| tbb, queue per thread | **< 0.0001 to 0.0204** | < 0.024 | **0%** |
| tbb, tasks | 31.98 to 31.99 | < 0.021 | 99.90% |
| work contracts, their driver, 1 to 8 threads † | 0.0002 to 0.0014 | < 0.036 | **0%** |

```
bench/report.py --filter 'bm_(fairness|tbb_q_fairness|tbb_task_fairness)/' --cols inflight,threads \
    --metrics task_cv,thread_cv,coverage_failure_pct --rounds 3
```

**The `thread_cv` cells are noisy**: almost every cell carries a `~` flag. Near zero, small absolute changes in the third decimal place cause tenfold relative swings between rounds.

**`inflight` 64 stays in the same band as `inflight` 1**, under 0.0001 at one thread and 0.0153 at eight threads. When a release returns an entry to its source context, held items likely go back where they left; that mechanism is a hypothesis, while the number is measured.

**The shared queue stays between < 0.0001 and 0.0019.** The per-thread queue reaches 0.0204, against joblet's 0.0126 at `inflight` 1. **Work Contracts is tighter at the top of the range**, at 0.0014 against joblet's 0.0153 (from the `subtree=64` maximum contention table of `wc_ref`).

### Zen+: fairness
<!-- machine: benchmark_zen_plus.md -->

| | task_cv | thread_cv | coverage failure |
|---|---|---|---|
| joblet, inflight 1 | **0.0000 to 0.0153** | same as task_cv | **0%** |
| joblet, inflight 64 | **0.0000 to 0.0266** | same as task_cv | **0%** |
| tbb, one shared queue | 0.0000 to 0.0139, 1.73 at the other end | < 0.145 | 0%, 75.00% at the other end |
| tbb, queue per thread | **0.0000 to 0.0666** | < 0.067 | **0%** |
| tbb, tasks | 31.98 to 31.99 | < 0.024 | 99.90% |
| work contracts, their driver, 1 to 32 threads † | 0.0003 to 0.042 | < 0.221 | **0%** |

```
bench/report.py --filter 'bm_(fairness|tbb_q_fairness|tbb_task_fairness)/' --cols inflight,threads --metrics task_cv,thread_cv,coverage_failure_pct --rounds 3
```

**Above one thread, `task_cv` matches `thread_cv` to every printed digit**: 0.0193/0.0193 at 16 threads, 0.0116/0.0116 at 32 threads, and 0.0038/0.0038 at weight 64. **`inflight` 64 ranges from 0.0000 to 0.0266**, with 16-thread weight 0 upper bounds of 0.0868 and 0.1003. A CV of 0.10 reflects about 10% thread imbalance; a CV of 0.004 is under 1%.

**At 32 threads, the shared queue fails both fairness and coverage in Zen+'s bad state.** Up to 16 threads, its `task_cv` stays under 0.006 while `thread_cv` reaches 0.131. At 32 threads, good rounds show `task_cv` of 0.005 to 0.015 and 0% coverage failure, while bad rounds reach 0.34 to 1.73 and 0.10% to 75.00% coverage failure (against joblet's 0.0116 and 0%). That failure is [the 32-thread collapse](../benchmark_zen_plus.md#what-this-machine-does-to-a-number) caused by 32 threads contending on two cache lines, also seen in [the oversubscription row](scaling.md#zen-oversubscription).

### Both machines: fairness

- **Joblet has zero coverage failure on every row on both machines**, and `task_cv` equals `thread_cv` above one thread: [under 0.016 over 8 threads on the M1](#m1-max-fairness) and [at most 0.020 over 32 threads on Zen+ (up to 0.10 at the upper end of a cell)](#zen-fairness).
- **oneTBB's tasks starve identically on both machines** at 99.90% coverage failure.
- **The shared queue is among the fairest arms on the M1 and fails at 32 threads on Zen+**: [under 0.0019 at 8 threads](#m1-max-fairness) against [1.73 with up to 75% coverage failure in Zen+'s bad state](#zen-fairness). Work fairness and thread fairness are distinct guarantees, and FIFO order holds only while threads make progress.

## Fairness when the population fits in one leaf

**Result: a single-leaf population per thread neither hurts nor helps fairness on either machine.** The free-entry caches choose which slot an add reuses inside a leaf, while the descent bias chooses which joblet a removal takes; the two mechanisms are independent.

`bm_fairness` holds 1024 joblets per thread (16 leaves), so descents cross leaves and adds refill the free-entry cache every eight operations. At 64 joblets per thread, the free-entry caches handle every add and removal, the tree's free masks stay untouched after setup, and the descent bias cycles only on its lowest lane. `bm_fairness_resident` sweeps population size, with `bm_fairness` included as the control. Cells report `task_cv` / `thread_cv` / `owner_cv` / coverage failure, where `resident` is joblets per thread. **The command names two keys so `bm_fairness` appears in the table**: it has no `resident` axis, pivots on `threads`, and adds two weight rows per window. Every multi-thread cell carries a `~` flag because CVs near zero have high relative variance.

**Coverage failure is zero in every cell.** **At one thread and `inflight` 1, one leaf is exact**: `resident` 8 and 64 read exact 0, whereas 1024 reads 0.0000 (non-zero, rounded). Inside one leaf, N removals cover all N joblets with equal counts. At `inflight` 4, all three sizes read 0.0000 because held items re-enter out of order. **`owner_cv` is 0 in every cell**: each thread serves only its own subtree, so all residual spread is thread imbalance. Neither rival has subtrees or entry caches, so there is no comparison arm.

### M1 Max: one leaf
<!-- machine: benchmark_m1_max.md -->

|  | resident 8 | resident 64 | resident 1024 | threads 1 | threads 4 | threads 8 |
|---|---|---|---|---|---|---|
| inflight:1 threads:1 | 0 / 0 / 0 / 0 | 0 / 0 / 0 / 0 | 0.0000~[0.0000] / 0 / 0 / 0 | - | - | - |
| inflight:1 threads:4 | 0.0018~[0.1889] / 0.0018~[0.1889] / 0 / 0 | 0.0012~[0.0013] / 0.0012~[0.0013] / 0 / 0 | 0.0006~[0.0025] / 0.0006~[0.0025] / 0 / 0 | - | - | - |
| inflight:1 threads:8 | 0.0095~[0.0126] / 0.0095~[0.0126] / 0 / 0 | 0.0108~[0.0126] / 0.0108~[0.0126] / 0 / 0 | 0.0132~[0.0146] / 0.0132~[0.0146] / 0 / 0 | - | - | - |
| bm_fairness inflight:1 weight:0 | - | - | - | 0.0000 / 0 / - / 0 | 0.0031~[0.0075] / 0.0031~[0.0075] / - / 0 | 0.0129~[0.0198] / 0.0129~[0.0198] / - / 0 |
| bm_fairness inflight:1 weight:64 | - | - | - | 0.0001~[0.0001] / 0 / - / 0 | 0.0009~[0.0033] / 0.0009~[0.0033] / - / 0 | 0.0164~[0.0193] / 0.0164~[0.0193] / - / 0 |
| inflight:4 threads:1 | 0.0000 / 0 / 0 / 0 | 0.0000~[0.0000] / 0 / 0 / 0 | 0.0000~[0.0000] / 0 / 0 / 0 | - | - | - |
| inflight:4 threads:4 | 0.0010~[0.0015] / 0.0010~[0.0015] / 0 / 0 | 0.0009 / 0.0009 / 0 / 0 | 0.0020~[0.0024] / 0.0020~[0.0024] / 0 / 0 | - | - | - |
| inflight:4 threads:8 | 0.0084~[0.0137] / 0.0084~[0.0137] / 0 / 0 | 0.0097~[0.0357] / 0.0097~[0.0357] / 0 / 0 | 0.0139~[0.0171] / 0.0139~[0.0171] / 0 / 0 | - | - | - |
| bm_fairness inflight:64 weight:0 | - | - | - | 0.0000~[0.0000] / 0 / - / 0 | 0.0012~[0.0017] / 0.0012~[0.0017] / - / 0 | 0.0107~[0.0159] / 0.0107~[0.0159] / - / 0 |
| bm_fairness inflight:64 weight:64 | - | - | - | 0.0001~[0.0001] / 0 / - / 0 | 0.0007~[0.0022] / 0.0007~[0.0022] / - / 0 | 0.0139~[0.0172] / 0.0139~[0.0172] / - / 0 |

```
bench/report.py --filter 'bm_fairness(_resident)?/' --cols resident,threads \
    --metrics task_cv,thread_cv,owner_cv,coverage_failure_pct --rounds 3
```

**At eight threads, CV rises slightly with population size.** At `inflight` 1, `resident` 8, 64, and 1024 read 0.0095, 0.0108, and 0.0132. At `inflight` 4, they read 0.0084, 0.0097, and 0.0139. All of these cells carry ranges, and `bm_fairness` spans 0.0107 to 0.0164 across its four eight-thread rows.

### Zen+: one leaf
<!-- machine: benchmark_zen_plus.md -->

|  | resident 8 | resident 64 | resident 1024 | threads 1 | threads 16 | threads 32 |
|---|---|---|---|---|---|---|
| inflight:1 threads:1 | 0 / 0 / 0 / 0 | 0 / 0 / 0 / 0 | 0.0000~[0.0000] / 0 / 0 / 0 | - | - | - |
| inflight:1 threads:16 | 0.0156~[0.0888] / 0.0156~[0.0888] / 0 / 0 | 0.0035~[0.1240] / 0.0035~[0.1240] / 0 / 0 | 0.0579~[0.1518] / 0.0579~[0.1518] / 0 / 0 | - | - | - |
| inflight:1 threads:32 | 0.0821~[0.1928] / 0.0821~[0.1928] / 0 / 0 | 0.0248~[0.1632] / 0.0248~[0.1632] / 0 / 0 | 0.0186~[0.0653] / 0.0186~[0.0653] / 0 / 0 | - | - | - |
| bm_fairness inflight:1 weight:0 | - | - | - | 0.0000~[0.0000] / 0 / - / 0 | 0.0559~[0.1072] / 0.0559~[0.1072] / - / 0 | 0.0087~[0.0653] / 0.0087~[0.0653] / - / 0 |
| bm_fairness inflight:1 weight:64 | - | - | - | 0~[0.0002] / 0 / - / 0 | 0.0092~[0.0319] / 0.0092~[0.0319] / - / 0 | 0.0052~[0.0750] / 0.0052~[0.0750] / - / 0 |
| inflight:4 threads:1 | 0~[0.0000] / 0 / 0 / 0 | 0.0000~[0.0000] / 0 / 0 / 0 | 0.0000~[0.0000] / 0 / 0 / 0 | - | - | - |
| inflight:4 threads:16 | 0.0050~[0.1669] / 0.0050~[0.1669] / 0 / 0 | 0.0216~[0.1188] / 0.0216~[0.1188] / 0 / 0 | 0.0168~[0.1041] / 0.0168~[0.1041] / 0 / 0 | - | - | - |
| inflight:4 threads:32 | 0.0208~[0.2254] / 0.0208~[0.2254] / 0 / 0 | 0.0094~[0.1709] / 0.0094~[0.1709] / 0 / 0 | 0.0084~[0.0586] / 0.0084~[0.0586] / 0 / 0 | - | - | - |
| bm_fairness inflight:64 weight:0 | - | - | - | 0.0000 / 0 / - / 0 | 0.0163~[0.0987] / 0.0163~[0.0987] / - / 0 | 0.0072~[0.0574] / 0.0072~[0.0574] / - / 0 |
| bm_fairness inflight:64 weight:64 | - | - | - | 0.0001~[0.0002] / 0 / - / 0 | 0.0039~[0.0479] / 0.0039~[0.0479] / - / 0 | 0.0039~[0.0508] / 0.0039~[0.0508] / - / 0 |

```
bench/report.py --filter 'bm_fairness(_resident)?/' --cols resident,threads \
    --metrics task_cv,thread_cv,owner_cv,coverage_failure_pct --rounds 3
```

**Above one thread, the order across populations flips with thread count.** At 32 threads, smaller populations read higher: `resident` 8 reads 0.0821 and 0.0208, `resident` 64 reads 0.0248 and 0.0094, and 1024 reads 0.0186 and 0.0084. At 16 threads, 1024 is highest at `inflight` 1 and 64 is highest at `inflight` 4. `bm_fairness` spans 0.0039 to 0.0559 at 16 and 32 threads, inside the same band.

### Both machines: one leaf

- **Both machines read exact 0 at one thread and `inflight` 1 for a single leaf**, and neither shows a consistent population order above one thread ([M1](#m1-max-one-leaf), [Zen+](#zen-one-leaf)). One leaf neither hurts nor helps fairness, even at 32 threads.

## Fairness and who owns the population

**Result: when one thread seeds the entire population, the stolen partition never heals, and its spread matches a simple model on both machines.** One shared subtree lets every thread reach every joblet, at a high time cost: up to 149x on Zen+ for a single-leaf population. No round starves on either machine.

`add` publishes into the caller's own subtree, not into the leaf a joblet came from. A resident population therefore partitions across subtrees according to which thread added each item. `bm_fairness` seeds round-robin, so its partition is even. `bm_fairness_one_subtree` lets one thread seed the whole population into its own subtree, so all other threads must steal. Cells report `task_cv` / `affinity_pct` / `owner_cv` / coverage failure / ns per op.

The sweep varies two controls. **population** separates leaf-local effects from refills: 64 fits in one leaf (caches answer every op), while 2048 spans 32 leaves (caches refill constantly). **subtrees** controls whether steals can move ownership: one subtree per thread lets thieves move joblets into their own subtrees, while one subtree for the whole team aliases every context onto subtree 0 (the same layout as a tree with more threads than subtrees).

**Read `affinity_pct` before `owner_cv`**; see [benchmark.md](../benchmark.md#how-to-read-this) for the definition of the pair.

**With one subtree per thread, the partition never heals.** A thief scans the root only when its own subtree is empty. Once it steals and adds items back into its own subtree, future removals hit its local path. Each thief captures its `inflight` window and never steals again, so `owner_cv` follows directly from arithmetic.

**The leaf size does not cause the spread.** Because each thief captures only its `inflight` window regardless of total population, the service-rate ratio between captured and other joblets grows with population. Larger populations make `task_cv` worse. **`task_cv` drops as `inflight` grows**: a thief with `w` joblets runs each one `w` times less often, while a thief whose subtree empties on every removal pays a root-mask cascade on each add and clear, which slows it down. The second effect dominates on both machines; read `owner_cv` to see the partition itself.

**To avoid this imbalance, seed from every thread that will drain the tree** (as `bm_fairness` does). **Use one subtree per thread, seeded by the consumer threads.** No rival arm appears here: a per-thread queue faces the same trade-off, without subtrees or steals.

### M1 Max: ownership
<!-- machine: benchmark_m1_max.md -->

|  | subtrees 1 | subtrees 4 | subtrees 8 |
|---|---|---|---|
| inflight:1 population:64 threads:1 | 0 / 100.0 / 0 / 0 / 14.89 | - | - |
| inflight:1 population:64 threads:4 | 0.0012~[0.0030] / 25.34 / 1.70 / 0 / 73.92~[80.46] | 2.97 / 100.00 / 1.62 / 0 / 5.00 | - |
| inflight:1 population:64 threads:8 | 0.0010~[0.0012] / 12.66 / 1.27~[2.55] / 0 / 97.46 | - | 2.31 / 100.00 / 2.32 / 0 / 2.68 |
| inflight:1 population:2048 threads:1 | 0.0000~[0.0000] / 100.0 / 0 / 0 / 15.03~[15.96] | - | - |
| inflight:1 population:2048 threads:4 | 0.0112~[0.0191] / 25.10 / 0.7792~[1.68] / 0 / 8.39~[9.68] | 17.72 / 100.00 / 1.73 / 0 / 5.03 | - |
| inflight:1 population:2048 threads:8 | 0.0287 / 12.64 / 0.7056~[1.04] / 0 / 7.91 | - | 12.61~[14.34] / 100.00 / 2.59 / 0 / 2.56~[2.71] |
| inflight:4 population:64 threads:1 | 0.0000~[0.0000] / 100.0 / 0 / 0 / 13.41 | - | - |
| inflight:4 population:64 threads:4 | 0.0009~[0.0010] / 25.38 / 1.66 / 0 / 79.47~[85.74] | 1.26 / 100.0 / 1.30 / 0 / 4.51 | - |
| inflight:4 population:64 threads:8 | 0.0009~[0.0299] / 12.64~[14.29] / 1.15~[2.55] / 0 / 97.03 | - | 0.7945 / 100.00 / 1.32 / 0 / 2.41 |
| inflight:4 population:2048 threads:1 | 0.0000~[0.0000] / 100.0 / 0 / 0 / 13.46 | - | - |
| inflight:4 population:2048 threads:4 | 0.0009~[0.0019] / 25.04 / 0.5833~[0.9008] / 0 / 6.98~[7.74] | 3.41~[5.29] / 100.00 / 1.63 / 0 / 3.51~[3.78] | - |
| inflight:4 population:2048 threads:8 | 0.0027~[0.0030] / 12.57 / 1.22~[2.05] / 0 / 5.30 | - | 3.87~[5.08] / 100.00 / 2.41 / 0 / 1.95~[2.10] |

```
bench/report.py --filter 'bm_fairness_one_subtree/' --cols subtrees,threads \
    --metrics task_cv,affinity_pct,owner_cv,coverage_failure_pct,ns_per_op --rounds 3
```

**Coverage failure is 0 in every round of every cell.** Each `subtrees == threads` cell runs in 1.95~[2.10]ns to 5.03ns.

| threads | inflight | population | the partition it predicts | its `owner_cv` | measured |
|---|---|---|---|---|---|
| 4 | 1 | 64 | 61, then 1 each | 1.624 | 1.62 |
| 8 | 1 | 64 | 57, then 1 each | 2.315 | 2.32 |
| 4 | 4 | 64 | 52, then 4 each | 1.299 | 1.30 |
| 8 | 4 | 64 | 36, then 4 each | 1.323 | 1.32 |
| 4 | 1 | 2048 | 2045, then 1 each | 1.729 | 1.73 |
| 8 | 1 | 2048 | 2041, then 1 each | 2.635 | 2.59 |
| 4 | 4 | 2048 | 2036, then 4 each | 1.719 | 1.63 |
| 8 | 4 | 2048 | 2020, then 4 each | 2.604 | 2.41 |

*No separate command: the measured column comes from the `subtrees == threads` cells above.*

**Five of eight cells match the model to three digits.** The three exceptions are all at population 2048 and sit 2% to 7% below prediction because the partition had not fully settled before the window ended.

**`task_cv` drops with `inflight` in all four pairs**: from 2.97 to 1.26 and 2.31 to 0.79 at population 64, and from 17.72 to 3.41~[5.29] and 12.61~[14.34] to 3.87~[5.08] at 2048.

**One shared subtree yields lower `task_cv` at population 64.** At eight threads it reads 0.0010~[0.0012] at `inflight` 1 and 0.0009~[0.0299] at `inflight` 4, below the 0.0016 to 0.0051 band of evenly seeded rows; four threads read 0.0012~[0.0030] and 0.0009~[0.0010]. At population 2048 and eight threads it reads 0.0287 and 0.0027~[0.0030], one above and one inside that band.

**One shared subtree is slow at population 64**: 73.92~[80.46]ns to 97.46ns per op against 2.41ns to 5.00ns with one subtree per thread (and 13.41ns to 14.89ns at one thread), because every thread contends on the same leaf cache line. At population 2048 it reads 5.30ns to 8.39~[9.68]ns against 1.95~[2.10]ns to 5.03ns.

### Zen+: ownership
<!-- machine: benchmark_zen_plus.md -->

|  | subtrees 1 | subtrees 16 | subtrees 32 |
|---|---|---|---|
| inflight:1 population:64 threads:1 | 0 / 100.0 / 0 / 0 / 16.74 | - | - |
| inflight:1 population:64 threads:16 | 0.0053~[0.0060] / 10.67 / 3.75 / 0 / 85.49 | 1.58 / 100.00 / 2.90 / 0 / 1.57 | - |
| inflight:1 population:64 threads:32 | 0.0066~[0.0126] / 6.60~[7.69] / 5.39 / 0 / 153.4 | - | 0.9520 / 100.00 / 2.78 / 0 / 1.03~[1.15] |
| inflight:1 population:2048 threads:1 | 0.0000~[0.0000] / 100.0 / 0 / 0 / 16.85 | - | - |
| inflight:1 population:2048 threads:16 | 0.0105 / 6.88 / 3.34~[3.87] / 0 / 5.76 | 9.44~[10.56] / 100.00 / 3.74 / 0 / 1.53 | - |
| inflight:1 population:2048 threads:32 | 0.0056~[0.0064] / 3.30 / 2.69~[3.44] / 0 / 5.80~[6.45] | - | 7.43 / 100.00 / 5.38 / 0 / 1.03~[1.15] |
| inflight:4 population:64 threads:1 | 0.0000~[0.0000] / 100.0 / 0 / 0 / 16.74 | - | - |
| inflight:4 population:64 threads:16 | 0.0020~[0.0023] / 10.92 / 2.74~[3.68] / 0 / 104.0 | 0.0100~[0.2416] / 100.00 / 0 / 0 / 1.62~[1.84] | - |
| inflight:4 population:2048 threads:1 | 0.0000~[0.0000] / 100.0 / 0 / 0 / 16.95 | - | - |
| inflight:4 population:2048 threads:16 | 0.0079~[0.0089] / 6.45 / 1.44~[2.33] / 0 / 4.83~[5.10] | 2.90~[3.24] / 100.00 / 3.24 / 0 / 1.17~[1.25] | - |
| inflight:4 population:2048 threads:32 | 0.0080~[0.0098] / 3.24~[3.65] / 1.54~[2.94] / 0 / 5.26~[7.01] | - | 2.31~[2.93] / 100.00 / 3.96~[4.62] / 0 / 0.9217~[1.04] |

```
bench/report.py --filter 'bm_fairness_one_subtree/' --cols subtrees,threads \
    --metrics task_cv,affinity_pct,owner_cv,coverage_failure_pct,ns_per_op --rounds 3
```

**The table omits `inflight` 4, population 64, and 32 threads.** Thirty-two workers cannot hold 128 items out of a 64-item tree. `register_fairness_one_subtree_sweep` skips any point where `threads * inflight > population`, and only Zen+ hits that condition.

**Coverage failure is 0 in every round of every cell.**

**The partition never heals on Zen+ either.** `affinity_pct` is 100.00 in every `subtrees == threads` cell, against 3.24 to 11.20 in multi-thread `subtrees 1` cells (where an even split gives 3.1% at 32 threads and 6.3% at 16). `owner_cv` ranges from 2.78 to 5.39. Bulk steals capture more per steal, but predicted `owner_cv` also grows with thread count, so these rows do not separate the two effects.

**Population 2048 widens `task_cv` over population 64**: 9.44~[10.56] against 1.58 at 16 threads, and 7.43 against 0.9520 at 32 threads. **`task_cv` drops with `inflight`**: at 16 threads, from 1.58 to 0.0100~[0.2416] at population 64 and from 9.44~[10.56] to 2.90~[3.24] at 2048; at 32 threads, from 7.43 to 2.31~[2.93] at 2048.

**One shared subtree yields much lower `task_cv`**: 0.0020 to 0.0105 against 0.0100 to 9.44, because no joblet has a fixed owner. **The cost is heavy contention**: at population 64, one subtree takes 85.49ns to 153.4ns per op against 1.03ns to 1.62ns with one subtree per thread (**54x to 149x slower**), as 32 workers contend on one leaf line. At population 2048, it takes 4.83ns to 5.80ns against 0.92ns to 1.53ns (**3.2x to 6.3x slower**). **The 149x penalty comes from single-leaf contention, not from the subtree itself.**

### Both machines: ownership

- **The partition never heals on either machine.** On the M1, `owner_cv` matches the model [to three digits in five of eight cells](#m1-max-ownership); on Zen+, `owner_cv` reaches [2.78 to 5.39](#zen-ownership) at four times the thread count.
- **Larger populations widen `task_cv` and wider `inflight` windows narrow it on both machines.**
- **One shared subtree costs time on both machines**: [up to 97.5ns per op on the M1](#m1-max-ownership) and [up to 153ns on Zen+](#zen-ownership) at population 64, while keeping `task_cv` below the evenly seeded band ([0.0009 to 0.0012 on the M1](#m1-max-ownership)).
- **Coverage failure is 0 in every round of every cell** on [the M1](#m1-max-ownership) and on [Zen+](#zen-ownership); see [descent_bias.md](../details/descent_bias.md#per-leaf-residency-bound-k_max_leaf_residency) for the residency bound.
