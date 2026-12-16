# Benchmarks: steal policy and masked removal

This document measures masked removal and steal-order policies across single-thread hits and misses, urgent-work latency, task graphs, fork-join trees, and fairness. All measurements here run on Zen+, where Windows pins workers to cores and CCXs so topology tiers apply.

[benchmark.md](../benchmark.md) explains how to read a cell. [benchmark_zen_plus.md](../benchmark_zen_plus.md#the-machine) describes the test machine.

| question | Zen+ |
|---|---|
| [A removal limited to some priorities](#a-removal-limited-to-some-priorities) | [hits match default; blocked steal-mask miss costs 5.42ns](#zen-priority-mask) |
| [How long urgent work waits under a steal mask](#how-long-urgent-work-waits-under-a-steal-mask) | [matches default median 1.2us to 1.7us](#zen-steal-latency) |
| [Task graph under a steal mask](#task-graph-under-a-steal-mask) | [no policy wins every shape without data](#zen-task-graph-steal-mask) |
| [Task graph when a steal moves memory](#task-graph-when-a-steal-moves-memory) | [tiers beat default on `stencil` by 1.4% to 43.4%](#zen-task-graph-steal-data) |
| [Fork join under a steal mask](#fork-join-under-a-steal-mask) | [250ns tiers win 7 of 8 cells at 32 threads](#zen-fork-join-steal-mask) |
| [Fork join when a steal moves memory](#fork-join-when-a-steal-moves-memory) | [250ns tiers span -18.8% to +2.7% on 2MB to 32MB](#zen-fork-join-steal-data) |
| [Fairness under a steal mask](#fairness-under-a-steal-mask) | [coverage failure is 0 everywhere](#zen-fairness-steal-mask) |
| [Fairness when the work owns memory](#fairness-when-the-work-owns-memory) | [tiers match default; coverage failure is 0](#zen-fairness-steal-data) |

## A removal limited to some priorities

**Result: on Zen+, a masked removal hit costs the same as the default removal at every priority.** An empty-tree miss costs 2.69ns with all priorities enabled against 2.29ns for the default, and 1.12ns with one priority when the caller inlines the search. A miss blocked by a steal mask while another subtree holds work costs 5.42ns. The M1 Max is not measured yet.

`try_remove` provides a second overload that takes a priority mask and a steal mask. These rows enable all subtrees in the steal mask except `mask 3`. The masked overload uses its own search loop so the default `try_remove` keeps its loop with no extra branch; see `[Priority Mask]` in `joblet_tree.impl.h`. `bm_remove_hit_masked` and `bm_remove_miss_masked` mirror `bm_remove_hit` and `bm_remove_miss` with interleaved arms:

- `mask 0`: the default `try_remove` (control).
- `mask 1`: the masked call with all priorities enabled, matching the default behavior.
- `mask 2`: the masked call with only the active priority enabled (`low` on the miss row), so it tests one priority instead of all higher priorities.
- `mask 3` (miss row only): all priorities enabled and steal mask 0, while a second subtree holds one `low` joblet. This models a tiered worker that waits while work sits outside its tier.

All rows run on one thread, one subtree, with the compact joblet. `mask 3` adds a second subtree for the out-of-mask joblet.

### Zen+: priority mask
<!-- machine: benchmark_zen_plus.md -->

|  | mask 0 | mask 1 | mask 2 | mask 3 |
|---|---|---|---|---|
| `remove_miss_masked` | 2.29 | 2.69 | 1.12 | 5.42 |
| `remove_hit_masked` priority:0 | 9.77 | 9.81 | 9.81 | - |
| `remove_hit_masked` priority:1 | 9.81 | 9.81 | 9.81 | - |
| `remove_hit_masked` priority:2 | 9.77 | 9.72 | 9.81 | - |
| `remove_hit_masked` priority:3 | 9.77 | 9.86 | 9.77 | - |

```
bench/report.py --filter '^bm_remove_(hit|miss)_masked/' --cols mask --rounds 3 --markdown
```

**A hit costs the same as the default removal because both run a frameless search that jumps to a drain.** The masked search checks the enabled priorities without a call frame and jumps to the root-scan drain when its own subtree holds work. `mask 1` measures 9.72ns to 9.86ns and `mask 2` measures 9.77ns to 9.81ns, against 9.62ns to 10.01ns for the control.

**A miss with all priorities costs 0.40ns more than the default**: 2.69ns against 2.29ns. Both calls test four priorities and return from a leaf function.

**A miss blocked by the steal mask costs 5.42ns, which is the common case for a tiered worker that waits.** A steal mask may cause a miss, but it must not take lower-priority work than the default call would take (see [masked_removal.md](../details/masked_removal.md)). When the search finds work only outside the steal mask, it jumps to a second frameless leaf check that looks for allowed lower-priority work. `mask 3` finds none and misses.

**`mask 2` on the miss row measures an inlined search.** The benchmark passes a constant mask, and the compiler inlines the search for `mask 2` but calls it for `mask 1`. For one priority, the inlined search does two loads and a spill-count check. Callers with a constant mask get this speed; callers with a runtime mask measure closer to `mask 1`.

**A drain miss returns `nullptr` directly.** When the context's own subtree bit is stale, the drain clears the bit and returns `nullptr`, and the next call checks other subtrees and lower priorities. The default `try_remove` instead falls through to the root scan in the same call. Because deferred leaf clear leaves one stale bit each time a subtree empties, a loop around the masked call sees one extra `nullptr` there.

## How long urgent work waits under a steal mask

**Result: on Zen+, urgent work under topology-tiered steal masks waits the same time as under the
default walk.** Every column reads 1.3us to 1.7us at the median. Masked `try_remove` preserves
priority order: a steal mask can cause a miss, but it cannot return lower-priority work than the
default walk would return. **Idle loaders also take urgent work in 700ns to 800ns across all
columns**, because the deferred leaf clear leaves a stale bit that the held test treats as
lower-priority work. Without deferred clear, the tiers add 500ns to 800ns. The M1 Max is not
measured.

`bm_priority_latency_steal` replaces the loader removal in
[`bm_priority_latency`](priorities.md#how-long-urgent-work-waits) with a steal policy from
`bench_steal_policy.h`. **Because a loader always holds local work, a tiered policy hits on every
call and never widens past its first tier.** The probe lands in the prober's subtree, outside the
first tier (the SMT sibling) of nearly every loader. This row tests the priority-order rule under
masks; before this rule, tiered policies never served `realtime` or `normal` probes at 15 loaders.

At 15 loaders, each thread runs on its own physical core, so the first tier contains no other
worker. At 31 loaders, both SMT threads per core run, so the prober's SMT sibling includes the
prober's subtree in its first tier. The columns are:

- `steal 0`: default `try_remove` (control).
- `steal 1`: masked `try_remove` with all subtrees enabled.
- `steal 6`: topology tiers that widen after 250ns (recommended for memory-bound work).
- `steal 7`: `steal 6` preceded by an urgent-only call across all subtrees (a caller-side guard).
- `steal 8`: `steal 6` with all subtrees enabled on 1 call in 16 (an alternate caller-side guard).

The `low` probe is the control and no column picks it up. The command uses `--rounds 1` for the
same reason as the previous section.

**`bm_priority_latency_steal_idle` tests idle loaders.** A busy loader takes the probe on its next
call, so the busy row cannot measure a worker that runs out of work. An idle worker compares the
probe against nothing, so it reaches the probe only when its wait widens the steal mask. Here each
loader runs one `low` job, and the prober adds the probe before that job finishes, so every loader
becomes idle with the probe already present. The probe lands in a producer subtree that no worker
owns, so only the widest tier includes it. This row adds one column:

- `steal 5`: steal mask of 0, then all subtrees after 250ns.

Because this row reports no maximum, the command takes the best of three rounds. `steady_clock`
ticks at 100ns on Zen+ ([the platform document](../benchmark_zen_plus.md#the-machine)), so most
`~` flags represent one or two ticks.

### Zen+: steal latency
<!-- machine: benchmark_zen_plus.md -->

`p50_ns` / `p99_ns` / `timed_out` / `background_ops`:

|  | steal 0 | steal 1 | steal 6 | steal 7 | steal 8 |
|---|---|---|---|---|---|
| 15 loaders, `realtime`, no wait | 1800 / 2400 / 0 / 73.1M | 1700 / 2400 / 0 / 73.7M | - | - | - |
| 15 loaders, `realtime`, 250ns | - | - | 1700 / 2600 / 0 / 75.8M | 1700 / 2500 / 0 / 72.4M | 1600 / 2600 / 0 / 76.2M |
| 15 loaders, `normal`, no wait | 1700 / 2500 / 0 / 89.9M | 1600 / 2300 / 0 / 98.1M | - | - | - |
| 15 loaders, `normal`, 250ns | - | - | 1600 / 2100 / 0 / 93.7M | 1600 / 2300 / 0 / 91.7M | 1700 / 2100 / 0 / 94.5M |
| 15 loaders, `low`, no wait | 0 / 0 / 1.00 / 555.7M | 0 / 0 / 1.00 / 540.8M | - | - | - |
| 15 loaders, `low`, 250ns | - | - | 0 / 0 / 1.00 / 543.2M | 0 / 0 / 1.00 / 522.1M | 0 / 0 / 1.00 / 544.6M |
| 31 loaders, `realtime`, no wait | 1400 / 3200 / 0 / 189.5M | 1500 / 3000 / 0 / 176.0M | - | - | - |
| 31 loaders, `realtime`, 250ns | - | - | 1500 / 3200 / 0 / 240.3M | 1500 / 3200 / 0 / 123.4M | 1500 / 3200 / 0 / 163.7M |
| 31 loaders, `normal`, no wait | 1400 / 2900 / 0 / 284.1M | 1200 / 2900 / 0 / 190.6M | - | - | - |
| 31 loaders, `normal`, 250ns | - | - | 1300 / 3000 / 0 / 170.9M | 1300 / 3100 / 0 / 151.2M | 1400 / 3100 / 0 / 184.3M |
| 31 loaders, `low`, no wait | 0 / 0 / 1.00 / 783.3M | 0 / 0 / 1.00 / 755.6M | - | - | - |
| 31 loaders, `low`, 250ns | - | - | 0 / 0 / 1.00 / 756.9M | 0 / 0 / 1.00 / 649.7M | 0 / 0 / 1.00 / 732.6M |

```
bench/report.py --filter 'bm_priority_latency_steal/' --cols steal --metrics p50_ns,p99_ns,timed_out,background_ops --rounds 1 --markdown
```

**Every column dispatches the probe in 1.6us to 1.8us at the median at 15 loaders, and 1.2us to
1.5us at 31.** The p99 reads 2.1us to 2.6us at 15 loaders and 2.9us to 3.2us at 31. A busy loader
takes the probe on its next call because its held test sees local `low` work and forces the walk to
check higher priorities first.

**A `timed_out` value of 1 on an urgent probe comes from OS preemption, not from the tree.** At 31
loaders, 32 pinned threads occupy all 32 logical processors, so the OS preempts a loader between
removal and dispatch occasionally; a 915M-probe check found zero probes left in the tree without a
root bit.

**The `low` row measures the cost of a caller-side guard when no probe circulates.** Relative to
`steal 6`, the urgent-first guard (`steal 7`) completes 3.9% fewer ops at 15 loaders and 14.2%
fewer at 31 because each acquire makes two calls. The periodic guard (`steal 8`) completes 0.3%
more at 15 loaders and 3.2% fewer at 31. The tree's built-in rule makes both guards unnecessary;
see
[the graveyard](../graveyard/caller_priority_order_guard.md).

**Idle loaders.** `p50_ns` / `p99_ns`:

|  | steal 0 | steal 1 | steal 5 | steal 6 | steal 7 | steal 8 |
|---|---|---|---|---|---|---|
| 15 loaders, `realtime`, no wait | 800.0 / 1100 | 800.0~[900.0] / 2700 | - | - | - | - |
| 15 loaders, `realtime`, 250ns | - | - | 800.0~[900.0] / 2200~[2900] | 800.0 / 2000~[2900] | 800.0 / 2700 | 800.0 / 2100~[2700] |
| 15 loaders, `normal`, no wait | 800.0 / 1100 | 800.0 / 2800 | - | - | - | - |
| 15 loaders, `normal`, 250ns | - | - | 800.0 / 2300~[3000] | 800.0~[900.0] / 2500~[3000] | 800.0~[900.0] / 2600~[2900] | 800.0~[900.0] / 2800~[3000] |
| 15 loaders, `low`, no wait | 3300~[3700] / 5300~[5600] | 3400 / 5000~[5600] | - | - | - | - |
| 15 loaders, `low`, 250ns | - | - | 3400~[3900] / 5400 | 3200~[3600] / 5300 | 3100~[3500] / 5000 | 3600~[3900] / 5300~[5700] |
| 31 loaders, `realtime`, no wait | 700.0~[800.0] / 1500~[1700] | 1100~[1300] / 3300 | - | - | - | - |
| 31 loaders, `realtime`, 250ns | - | - | 1100~[1200] / 3400 | 1200 / 3500 | 1100~[1200] / 3400 | 1200 / 3500 |
| 31 loaders, `normal`, no wait | 700.0 / 1500~[1600] | 1000~[1300] / 3000~[3400] | - | - | - | - |
| 31 loaders, `normal`, 250ns | - | - | 1100~[1300] / 3400 | 1100~[1400] / 3400~[3600] | 1000~[1300] / 3200~[3500] | 1000~[1300] / 3400 |
| 31 loaders, `low`, no wait | 4000~[4600] / 6000~[6800] | 4100~[4700] / 6000~[6800] | - | - | - | - |
| 31 loaders, `low`, 250ns | - | - | 4400~[4700] / 6100~[6700] | 4400 / 6100 | 4100~[4600] / 6100 | 4200~[4500] / 6000~[6500] |

```
bench/report.py --filter 'bm_priority_latency_steal_idle/' --cols steal --metrics p50_ns,p99_ns --rounds 3 --markdown
```

**An idle loader takes urgent work in 700ns to 800ns at 15 loaders, and 800ns to 1.2us at 31.**
The deferred leaf clear causes this fast response. Removing the loader's single `low` job empties
its leaf but leaves the `low` bit set. Against an urgent probe, the held test treats that stale bit
as lower-priority work and dispatches the probe immediately.

**A `low` probe waits 3.3us to 4.4us at the median in every column, including the default walk.**
All loaders become idle at once, so every loader leaves a stale `low` bit in its subtree. A `low`
removal must clear those stale bits in other subtrees before it reaches the probe. Simultaneous
drain is the worst case; staggered idle transitions leave fewer stale bits, though this is not
measured.

**With deferred leaf clear disabled, the tier wait appears (500ns to 800ns at the median across all
priorities)**, and the `low` probe matches urgent probes in the controls, which confirms stale bits
as the cause of its 3.3us to 4.4us wait above. See
[priority_mask_skip_tiers.md](../graveyard/priority_mask_skip_tiers.md) for the disabled-deferral
analysis.

## Task graph under a steal mask

**Result: on Zen+, no steal-mask policy wins every shape.** A steal mask of 0 cuts `all_to_all` by 53% and `independent` by 14% at 32 threads, while it slows `stencil` by 3.0x and `random` by 1.2x to 1.9x. A mask that widens after 250ns of misses (timed with the cycle counter, as in Silk) slows `stencil` by 4% to 16% and `random` by up to 7%, whereas a 16-miss count slows `stencil` by 15% to 37% and `random` by 8% to 22%. Neither keeps the mask-0 gain on `all_to_all`, even with a longer wait. **No steal policy can keep that gain**: a mask of 0 runs each `all_to_all` traversal on one thread, and on `all_to_all` one thread beats 16 or 32 threads. The M1 is not measured.

When a worker's own subtree is empty, it scans the root. At full width on Zen+, that root scan costs `independent` more than it saves: a scratch build without root scans read 44.6us against 62.2us at 32 threads. See [what the root scan costs](../details/steal_order_policies.md#root-scan-cost-on-shapes-that-need-no-stealing) and [the steal order section](../details/steal_order_policies.md). The masked `try_remove` accepts a steal mask of allowed subtrees, so the caller can define a steal order without topology logic inside the tree. `bm_task_graph_steal` runs `bm_task_graph` (weight 0, unbatched) with one of these steal policies:

* `steal 0`: default `try_remove` (control)
* `steal 1`: masked `try_remove` with all subtrees enabled (same scope as default, different walk)
* `steal 2`: steal mask of 0 (local subtree only)
* `steal 3`: mask of 0, then all subtrees after `widen` consecutive misses
* `steal 4`: SMT sibling, then L3 (CCX), then all subtrees, each after `widen` consecutive misses (Windows only, requires pin order)
* `steal 5`: same as `steal 3`, after `widen` nanoseconds of misses
* `steal 6`: same as `steal 4`, after `widen` nanoseconds of misses (Windows only)

A hit resets policies 3 to 6 back to the narrowest tier. **The timed policies use the cycle counter (TSC on x86-64), as in Silk.** The benchmark calibrates ticks per nanosecond once outside the timed loop and converts `widen` to ticks. On each miss, a worker compares elapsed ticks since the first miss or last widen against that threshold. Silk waits 1us before it steals from its core sibling, so the sweep tests 250ns, 1us, and 4us. **Compare columns against `steal 1` as well as `steal 0`**, because the masked walk differs from the default walk. On Zen+, a masked hit [matches the default hit cost and a miss costs 0.24ns more](#a-removal-limited-to-some-priorities). Every shape seeds each chain in its column owner's subtree, so `steal 2` always completes.

### Zen+: task graph steal mask
<!-- machine: benchmark_zen_plus.md -->

Cells show `traversal_us` / `ns_per_op` / `miss_pct`. `ns_per_op` is the run mean and `traversal_us` is the best traversal, so a gap between them shows tail latency. Shapes 0 to 3 are `independent`, `stencil`, `all_to_all`, and `random`. At 16 threads:

|  | shape 0 | shape 1 | shape 2 | shape 3 |
|---|---|---|---|---|
| steal:0 threads:16 widen:0 | 56.20~[69.50] / 2.47~[3.12] / 4.90~[7.76] | 604.6~[645.3] / 22.37 / 4.27~[4.58] | 27856 / 886.1 / 95.16 | 1899 / 61.22 / 20.46~[24.77] |
| steal:1 threads:16 widen:0 | 55.90~[75.60] / 2.47~[3.21] / 4.49~[6.54] | 626.1~[659.2] / 22.73 / 7.30~[8.67] | 27157~[28848] / 880.5 / 93.44 | 1923 / 61.19 / 26.98~[31.63] |
| steal:2 threads:16 widen:0 | 52.60~[63.80] / 1.87~[3.01] / 36.71~[75.20] | 1730 / 57.64~[74.04] / 99.27 | 13398 / 424.3 / 99.89 | 2333 / 77.64~[138.6] / 99.46 |
| steal:3 threads:16 widen:16 | 54.30~[70.60] / 2.11~[3.59] / 4.30~[11.18] | 726.6 / 25.94 / 58.71 | 27365 / 873.7 / 96.47 | 2104 / 66.89 / 79.76 |
| steal:3 threads:16 widen:256 | 53.80~[68.00] / 2.16~[2.82] / 17.79~[27.06] | 1054~[1116] / 42.63~[45.30] / 95.26 | 29152 / 903.0 / 99.54 | 3272~[3503] / 106.6~[112.4] / 98.21 |
| steal:4 threads:16 widen:16 | 54.10~[69.60] / 2.30~[3.14] / 6.86~[11.55] | 795.1~[854.2] / 32.22~[34.62] / 69.84 | 27318 / 874.9 / 97.31 | 2140~[2307] / 71.55~[75.46] / 85.97 |
| steal:4 threads:16 widen:256 | 53.10~[69.00] / 2.10~[2.94] / 22.23~[34.78] | 1146~[1340] / 53.56~[58.00] / 97.07 | 27337 / 847.9 / 99.71 | 3557 / 116.2 / 98.85 |
| steal:5 threads:16 widen:250 | 55.30~[70.80] / 2.39~[3.14] / 3.07~[4.54] | 712.1 / 25.47 / 40.26 | 27481~[29296] / 886.8 / 90.53 | 2062 / 65.36 / 62.35 |
| steal:5 threads:16 widen:1000 | 54.70~[73.30] / 2.35~[3.24] / 4.21~[7.22] | 778.2~[828.5] / 28.96 / 62.91 | 28355~[29927] / 906.0 / 96.59 | 2278 / 72.10 / 80.30 |
| steal:5 threads:16 widen:4000 | 53.70~[69.90] / 2.38~[3.05] / 10.12~[15.09] | 1075 / 41.41 / 89.11 | 28911 / 906.0 / 99.44 | 3225 / 103.8 / 95.24 |
| steal:6 threads:16 widen:250 | 54.60~[69.80] / 2.39~[3.43] / 3.59~[6.19] | 748.3 / 29.55 / 46.67 | 27368~[28903] / 875.3 / 95.38 | 2137 / 69.48 / 70.73 |
| steal:6 threads:16 widen:1000 | 53.80~[67.00] / 2.28~[3.38] / 4.82~[9.12] | 834.7~[889.7] / 34.64~[36.65] / 69.66 | 27691 / 866.9 / 98.62 | 2527 / 83.62 / 87.08 |
| steal:6 threads:16 widen:4000 | 53.10~[68.10] / 2.13~[3.33] / 14.72~[21.93] | 1255 / 55.26 / 94.18 | 25515 / 789.7 / 99.68 | 3812 / 124.4 / 97.93 |

```
bench/report.py --filter 'bm_task_graph_steal/threads:16/' --cols shape \
    --metrics traversal_us,ns_per_op,miss_pct --rounds 3 --markdown
```

32 threads:

|  | shape 0 | shape 1 | shape 2 | shape 3 |
|---|---|---|---|---|
| steal:0 threads:32 widen:0 | 53.10~[58.60] / 3.07~[15.00] / 21.42~[95.03] | 633.4 / 21.87~[42.31] / 54.58~[97.29] | 21433~[36177] / 669.3~[1798] / 99.05 | 1661 / 54.06~[117.1] / 74.60~[99.08] |
| steal:1 threads:32 widen:0 | 55.00~[59.60] / 3.05~[26.13] / 24.26~[97.31] | 614.6~[646.4] / 22.03~[47.03] / 57.62~[98.08] | 21030~[34256] / 658.0~[2326] / 98.88 | 1635 / 53.62~[174.8] / 75.59~[99.49] |
| steal:2 threads:32 widen:0 | 45.50~[49.00] / 1.99~[25.37] / 60.99~[97.81] | 1873 / 60.70~[203.1] / 99.40 | 10028~[10767] / 376.0~[955.3] / 99.90 | 3205 / 116.2~[270.3] / 99.67 |
| steal:3 threads:32 widen:16 | 54.00 / 2.89~[24.16] / 17.24~[97.78] | 856.3 / 30.49~[51.34] / 84.62~[96.56] | 20748~[33563] / 651.8~[2400] / 99.04 | 2086 / 66.68~[135.3] / 86.86~[97.88] |
| steal:3 threads:32 widen:256 | 48.70 / 2.35~[22.93] / 33.50~[97.62] | 1452~[1529] / 54.54~[183.0] / 96.64 | 22279~[35914] / 691.4~[2183] / 99.64 | 3856 / 123.8~[361.6] / 98.43 |
| steal:4 threads:32 widen:16 | 48.40 / 2.96~[27.36] / 27.95~[97.79] | 836.5~[895.1] / 34.06~[83.21] / 72.70~[98.37] | 20418~[35614] / 745.4~[2125] / 99.76 | 2002 / 65.52~[176.5] / 88.50~[99.57] |
| steal:4 threads:32 widen:256 | 47.70 / 1.91~[26.20] / 28.43~[97.77] | 1221~[1413] / 53.36~[170.9] / 96.34 | 20943~[37565] / 654.3~[2091] / 99.77 | 3507 / 119.2~[399.9] / 98.79 |
| steal:5 threads:32 widen:250 | 56.20 / 2.87~[30.80] / 8.61~[95.71] | 693.4 / 23.96~[105.6] / 39.29~[98.35] | 21142~[30846] / 668.6~[1897] / 98.04 | 1754 / 57.01~[212.3] / 68.43~[98.71] |
| steal:5 threads:32 widen:1000 | 53.50~[58.40] / 2.81~[23.44] / 9.66~[94.56] | 779.3 / 26.11~[74.48] / 46.81~[97.39] | 21129~[33587] / 685.5~[2121] / 98.90 | 1864 / 68.32~[210.9] / 81.56~[98.62] |
| steal:5 threads:32 widen:4000 | 52.20~[56.40] / 3.08~[29.66] / 16.50~[96.03] | 993.7 / 35.12~[72.97] / 82.39~[97.34] | 21740~[33635] / 681.7~[1736] / 99.09 | 2420 / 77.53~[277.1] / 89.95~[99.06] |
| steal:6 threads:32 widen:250 | 50.00 / 2.75~[11.29] / 11.23~[90.27] | 688.7 / 28.68~[65.31] / 58.14~[95.01] | 21111~[33617] / 667.2~[1735] / 98.13 | 1736 / 56.25~[191.2] / 64.32~[96.79] |
| steal:6 threads:32 widen:1000 | 48.30 / 2.64~[24.30] / 10.57~[94.71] | 755.4 / 28.34~[59.78] / 49.94~[96.54] | 20861~[35584] / 655.5~[2031] / 98.56 | 1933 / 63.05~[259.5] / 80.49~[99.31] |
| steal:6 threads:32 widen:4000 | 47.70 / 2.30~[23.17] / 19.58~[95.27] | 900.9~[1027] / 39.45~[92.22] / 77.32~[97.65] | 20460~[32885] / 648.0~[1763] / 99.46 | 2789 / 90.31~[262.1] / 92.51~[98.58] |

```
bench/report.py --filter 'bm_task_graph_steal/threads:32/' --cols shape \
    --metrics traversal_us,ns_per_op,miss_pct --rounds 3 --markdown
```

**A steal mask of 0 wins `independent` and `all_to_all`, and loses `stencil` and `random`.** On `independent`, it drops time by 14.3% at 32 threads (45.50us against 53.10us; mean 1.99ns against 3.07ns) and by 6.4% at 16 threads (52.60us against 56.20us). On `all_to_all`, it cuts time by 53% at 32 threads (10028us against 21433us) and 52% at 16 threads (13398us against 27856us). On `stencil`, it costs 2.96x at 32 threads and 2.86x at 16 threads; on `random`, it costs 1.93x and 1.23x. Without steals, ready work likely waits in a subtree whose owner is busy (not directly measured).

**On `all_to_all`, a mask of 0 runs the entire traversal on one thread, which accounts for the full gain.** Every node in a layer decrements the next layer's counters in the same order, so the last node publishes all 64 next-layer nodes into its own subtree (`pub_per_group` reads 63.3 of 64) and runs the rest of the graph alone. Because the dense join degrades with thread count under steals (each decrement hits a remote cache line), one thread beats 16 or 32 threads, and any policy that allows steals within a traversal loses this serial gain. **Read `thread_cv` as spread over the full run, not over one traversal**, because the active thread changes across traversals.

**A miss-count threshold keeps little of the gain and most of the loss.** Against `steal 0`, `steal 3` and `steal 4` at `widen 16` slow `stencil` by 20.2% to 35.2% and `random` by 10.8% to 25.6%. On `independent` at 32 threads, they read 54.00us (+1.7%) and 48.40us (-8.9%). On `all_to_all` at 32 threads, they save only 3.2% and 4.7% against mask 0's 53%. `widen 256` slows `stencil` and `random` by another 45% to 85% over `widen 16`.

**A 250ns wait loses less than a miss count and keeps none of the `all_to_all` gain.** At 32 threads, `steal 5` and `steal 6` at `widen 250` slow `stencil` by 9.5% and 8.7% (693.4us and 688.7us against 633.4us) and `random` by 5.6% and 4.5% (1754us and 1736us against 1661us). At 16 threads, they slow `stencil` by 17.8% and 23.8% and `random` by 8.6% and 12.5%. On `independent` at 32 threads, they read 56.20us (+5.8%) and 50.00us (-5.8%), and on `all_to_all` about 1.5% under the control. **A longer wait approaches mask 0 on `independent` and degrades `stencil` and `random`**: at 4us and 32 threads, `independent` drops to 52.20us and 47.70us, while `stencil` slows by 42% to 57% and `random` by 46% to 68%. **`all_to_all` stays flat across wait times** (20460us to 21740us at 250ns, 1us, and 4us, against 10028us for mask 0), which confirms that only full serial execution produces the mask-0 gain.

**Topology tiers beat a single jump to all subtrees on `independent`, and do not decide the other shapes.** At 32 threads on `independent`, tiers win every pair: 48.40us against 54.00us at `widen 16`, and 50.00us against 56.20us at 250ns. On `stencil`, tiers trail at 16 threads (748.3us against 712.1us at 250ns) and match at 32 threads (688.7us against 693.4us). On `random`, the winner varies by cell. At 16 threads, no worker has an SMT sibling in the team, so the first tier equals mask 0.

**`steal 1` matches the default control.** It reads 55.00us against 53.10us on `independent` at 32 threads, 55.90us against 56.20us at 16 threads, and within 3.6% in either direction on the other three shapes.

## Task graph when a steal moves memory

**Result: on Zen+, when each graph column owns a data buffer of 16KB to 256KB, topology tiers beat the default on `stencil` by 1.4% to 43.4% and match or lead on `independent` (-18.3% to +2.8%).** With no buffer, the same 250ns tier policy loses `stencil` by 11.7% and 16.9%. **Tier order drives the win, not the wait**: a jump to all subtrees after 250ns matches the default, while 1us and 4us waits with tiers beat the default in 11 of 12 buffered cells. Mask 0 keeps each column on its owner; it spans 18% faster to 30% slower on `independent` and loses badly on `stencil`. The M1 is not measured.

[The steal mask section](#task-graph-under-a-steal-mask) uses zero-data jobs, so it measures policy overhead without cache locality benefits. Silk's steal order targets the opposite case: a task whose data lives in its core's cache should not move early to a distant core, because the thief pays cache misses on every line. The weighted payload rows cannot test this because their buffers belong to the thread rather than the task.

`bm_task_graph_steal_data` extends `bm_task_graph_steal`: **each column owns a buffer of `column_kb` KB, and each node writes every 64-byte cache line in its column's buffer once.** Writes place lines in Modified state in the core's cache. Before each traversal (outside the clock), each column owner writes its buffer so every buffer starts in its owner's cache and NUMA node. On `independent`, each chain carries its buffer across layers and a steal moves it to the thief. On `stencil`, each node also depends on its two neighbors but writes only its own column. At 128 columns, 16KB, 64KB, and 256KB total 2MB, 8MB, and 32MB, which fit inside core caches, combined L2 (8MB), and combined L3 (32MB); larger buffers would test DRAM regardless of policy. **One untouched guard page separates adjacent buffers**, because without it memory layout dominated the `independent` results; see [steal_order_policies.md](../details/steal_order_policies.md#page-separation-between-per-worker-buffers). `column_kb 0` is the zero-buffer control. All rows use weight 0, unbatched publish, and one subtree per worker.

### Zen+: task graph steal data
<!-- machine: benchmark_zen_plus.md -->

Cells show `traversal_us` / `miss_pct`. `independent`:

|  | column_kb 0 | column_kb 16 | column_kb 64 | column_kb 256 |
|---|---|---|---|---|
| shape:0 steal:0 threads:16 widen:0 | 55.90~[73.40] / 5.56~[9.40] | 454.5~[485.7] / 21.24~[29.73] | 1754~[1869] / 55.01~[62.48] | 11412~[14158] / 86.86 |
| shape:0 steal:0 threads:32 widen:0 | 53.70~[64.10] / 26.11~[97.25] | 465.1 / 57.44~[99.19] | 1606 / 73.31~[99.87] | 11275~[12398] / 91.29~[99.93] |
| shape:0 steal:1 threads:16 widen:0 | 56.10~[94.80] / 4.31~[8.66] | 375.4~[423.4] / 13.10~[26.72] | 1678 / 51.68~[55.27] | 11443~[12534] / 84.01 |
| shape:0 steal:1 threads:32 widen:0 | 57.80~[62.00] / 18.89~[96.99] | 404.8~[456.9] / 47.01~[99.14] | 1565 / 79.09~[99.43] | 11470~[31766] / 86.54~[99.96] |
| shape:0 steal:2 threads:16 widen:0 | 53.00~[85.20] / 32.81~[79.42] | 373.8~[480.6] / 65.37~[91.40] | 1866~[2050] / 96.59 | 14807~[24538] / 99.68 |
| shape:0 steal:2 threads:32 widen:0 | 45.50~[50.00] / 49.72~[96.42] | 397.5 / 89.76~[99.17] | 1528 / 95.02 | 12509~[14971] / 99.40 |
| shape:0 steal:5 threads:16 widen:250 | 55.00~[95.30] / 2.20~[6.01] | 373.9~[427.5] / 7.31~[16.04] | 1705~[1867] / 35.45~[37.65] | 11467~[13933] / 70.96~[76.23] |
| shape:0 steal:5 threads:32 widen:250 | 55.10~[59.90] / 8.53~[95.24] | 401.1~[449.4] / 38.07~[93.01] | 1574 / 60.89~[94.08] | 11546~[15247] / 84.44~[99.90] |
| shape:0 steal:6 threads:16 widen:250 | 53.70~[91.00] / 2.29~[7.17] | 371.6~[418.2] / 8.00~[18.18] | 1669~[1812] / 34.68~[39.49] | 11553~[13002] / 71.97 |
| shape:0 steal:6 threads:16 widen:1000 | 53.00~[93.30] / 2.49~[9.65] | 374.9~[437.1] / 11.71~[22.39] | 1681 / 39.99~[42.57] | 11427~[15302] / 73.95 |
| shape:0 steal:6 threads:16 widen:4000 | 53.80~[69.10] / 9.78~[21.57] | 369.0~[412.4] / 20.16~[33.11] | 1664~[1760] / 54.88~[80.59] | 11296~[12837] / 77.84 |
| shape:0 steal:6 threads:32 widen:250 | 49.80~[57.10] / 41.97~[96.38] | 405.0 / 35.47~[88.41] | 1538 / 58.83~[98.81] | 11588~[33202] / 79.51~[99.92] |
| shape:0 steal:6 threads:32 widen:1000 | 49.20~[52.10] / 10.68~[97.30] | 394.8~[420.4] / 37.78~[97.20] | 1548 / 90.06~[99.51] | 11587~[13478] / 76.53~[99.82] |
| shape:0 steal:6 threads:32 widen:4000 | 48.00 / 13.58~[96.01] | 387.9~[411.4] / 40.28~[91.36] | 1550 / 63.33~[99.58] | 11532~[40728] / 80.96~[99.91] |

```
bench/report.py --filter 'bm_task_graph_steal_data/.*shape:0/' --cols column_kb \
    --metrics traversal_us,miss_pct --rounds 3 --markdown
```

`stencil`:

|  | column_kb 0 | column_kb 16 | column_kb 64 | column_kb 256 |
|---|---|---|---|---|
| shape:1 steal:0 threads:16 widen:0 | 638.0 / 3.76~[9.47] | 2473~[2753] / 13.53~[31.30] | 10566 / 65.64~[69.37] | 56077~[65457] / 90.67~[99.90] |
| shape:1 steal:0 threads:32 widen:0 | 623.7 / 61.92~[98.46] | 4627 / 90.52~[99.81] | 19725~[64264] / 95.08~[99.98] | 87528~[181691] / 96.63 |
| shape:1 steal:1 threads:16 widen:0 | 646.9 / 7.67~[8.35] | 2589~[2767] / 16.31~[18.32] | 9967~[11240] / 61.17~[69.05] | 55530~[63515] / 88.48 |
| shape:1 steal:1 threads:32 widen:0 | 619.0 / 45.71~[98.75] | 4551 / 92.15~[99.88] | 20165~[33518] / 99.27 | 88583~[155221] / 95.09~[99.99] |
| shape:1 steal:2 threads:16 widen:0 | 1728 / 99.27 | 8939~[9661] / 99.86 | 41477~[55532] / 99.98 | 628542~[802390] / 100.00 |
| shape:1 steal:2 threads:32 widen:0 | 1897 / 99.42 | 9925~[10824] / 99.89 | 48848~[127630] / 99.98 | 752550~[1035725] / 100.00 |
| shape:1 steal:5 threads:16 widen:250 | 707.4 / 39.63 | 2686~[2851] / 53.79 | 9819~[11352] / 69.04~[73.97] | 54207~[61294] / 84.06 |
| shape:1 steal:5 threads:32 widen:250 | 700.9 / 48.44~[98.38] | 4440 / 82.65~[99.70] | 19191~[55258] / 92.46~[99.96] | 90132~[192840] / 96.25 |
| shape:1 steal:6 threads:16 widen:250 | 746.0 / 46.23 | 2439~[2585] / 57.63 | 7408~[8270] / 71.20 | 43317~[49992] / 86.05 |
| shape:1 steal:6 threads:16 widen:1000 | 872.8 / 69.22 | 2436~[2617] / 80.70 | 7895~[8577] / 88.99 | 46003~[54972] / 93.63 |
| shape:1 steal:6 threads:16 widen:4000 | 1178~[1263] / 94.21 | 2919~[3406] / 94.89 | 8778 / 97.10 | 49191~[56936] / 98.19 |
| shape:1 steal:6 threads:32 widen:250 | 696.7~[733.1] / 63.41~[96.77] | 2621 / 95.85 | 14700~[15555] / 91.30~[99.93] | 62033~[118602] / 97.46 |
| shape:1 steal:6 threads:32 widen:1000 | 724.3 / 52.10~[97.82] | 2424~[2637] / 78.30~[99.73] | 14487~[15607] / 92.21~[99.94] | 57781~[173220] / 94.31~[99.98] |
| shape:1 steal:6 threads:32 widen:4000 | 954.1~[1004] / 77.55~[97.53] | 2530 / 85.78~[99.55] | 14390~[16884] / 95.05~[99.95] | 64697~[148147] / 98.13 |

```
bench/report.py --filter 'bm_task_graph_steal_data/.*shape:1/' --cols column_kb \
    --metrics traversal_us,miss_pct --rounds 3 --markdown
```

**On `stencil`, topology tiers win at every buffer size and lose with no buffer.** At 250ns, tiers beat the default by 1.4%, 29.9%, and 22.8% at 16KB, 64KB, and 256KB with 16 threads, and by 43.4%, 25.5%, and 29.1% with 32 threads. With no buffer, they trail by 16.9% and 11.7%, which matches the steal-mask section. At 1us and 4us, tiers beat the default by 1.5% to 47.6% in 11 of 12 buffered cells, and trail by 18.0% at 4us, 16KB, and 16 threads. With no buffer, they trail by 13.5% to 84.6%.

**Tier order drives the win, not the wait.** A jump to all subtrees after 250ns spans 7.1% under to 8.6% over the default on buffered `stencil`, and `steal 1` stays within 5.7%. **The exact cause of the `stencil` win is not measured.** Tiers direct a thief first to its SMT sibling (shared L1 and L2) and then to its CCX (shared L3). Neighbor-column placement inside one CCX is not the reason: a pin order that separates neighbor columns across CCXs increases the tier advantage; see [the steal order section](../details/steal_order_policies.md).

**On `independent`, tiers match or lead the default with a buffer.** Tiers at 250ns, 1us, and 4us span 18.8% under to 2.8% over the default, and a single jump to all subtrees spans 17.7% under to 2.4% over. With no buffer, tiers at 250ns beat the default by 7.3% at 32 threads because they avoid root scans; see [the steal mask section](#task-graph-under-a-steal-mask).

**Mask 0 spans 18% faster to 30% slower on `independent` and loses on `stencil`.** On `independent` (16 and 32 threads), it reads 17.8% and 14.5% faster at 16KB, 6.4% slower and 4.9% faster at 64KB, and 29.7% and 10.9% slower at 256KB. On buffered `stencil`, it slows down by 1.92x to 11.2x. Every column stays with its owner, so no cache lines move, and the traversal waits on the slowest worker.

## Fork join under a steal mask

**Result: on Zen+, 250ns topology tiers win seven of eight 32-thread cells, costing at most 1.9% at 32 threads and up to 10.8% at 16 threads.** A steal mask of 0 leaves most of the tree on worker 0 and costs 2.4x to 5.6x. A 16-miss threshold before wide steals costs up to 37.4% at weight 64 and 32 threads. The M1 is not measured.

`bm_fork_join_steal` runs `bm_fork_join` (one subtree per worker, unbatched) with the steal policies from [When a steal is limited to some subtrees](#task-graph-under-a-steal-mask) (`bench/sources/bench_steal_policy.h`). It tests the policies that performed best on `bm_task_graph_steal`: a 16-miss threshold and a 250ns delay.

**Worker 0 seeds the root in its own subtree**, so every other worker must steal to enter the tree, and workers on thin branches steal again during unbalanced runs. This is the opposite of `independent`, where narrow masks win. **A steal mask of 0 approximates serial execution** rather than a parallel schedule. Compare every column against both `steal 0` (default) and `steal 1` (all-subtree masked call).

### Zen+: fork join steal mask
<!-- machine: benchmark_zen_plus.md -->

`traversal_us` / `thread_cv`. Shape 0 is balanced and shape 1 unbalanced. 16 threads, weight 0:

|  | shape 0 | shape 1 |
|---|---|---|
| branching:2 steal:0 threads:16 weight:0 widen:0 | 507.1 / 0.2145~[0.3240] | 577.9~[645.2] / 0.0492~[0.0854] |
| branching:2 steal:1 threads:16 weight:0 widen:0 | 491.3~[541.2] / 0.2441~[0.3381] | 580.5~[650.1] / 0.0430~[0.1083] |
| branching:2 steal:2 threads:16 weight:0 widen:0 | 2107 / 2.04 | 2367 / 2.09 |
| branching:2 steal:3 threads:16 weight:0 widen:16 | 508.2~[540.8] / 0.2977~[0.3550] | 588.4~[697.7] / 0.0601~[0.1209] |
| branching:2 steal:4 threads:16 weight:0 widen:16 | 501.5 / 0.3869~[0.5813] | 514.0~[703.0] / 0.0772~[0.1369] |
| branching:2 steal:5 threads:16 weight:0 widen:250 | 463.3~[532.1] / 0.2793~[0.3988] | 638.7~[685.2] / 0.0575~[0.0754] |
| branching:2 steal:6 threads:16 weight:0 widen:250 | 508.5 / 0.3345~[0.4302] | 584.5~[679.0] / 0.0731~[0.0987] |
| branching:8 steal:0 threads:16 weight:0 widen:0 | 283.2~[326.9] / 0.2662~[0.3217] | 539.1~[640.0] / 0.0648~[0.0901] |
| branching:8 steal:1 threads:16 weight:0 widen:0 | 299.5~[325.0] / 0.2415~[0.2867] | 574.0~[644.8] / 0.0600~[0.0947] |
| branching:8 steal:2 threads:16 weight:0 widen:0 | 1600 / 2.08 | 1645~[1890] / 1.84 |
| branching:8 steal:3 threads:16 weight:0 widen:16 | 312.1~[356.8] / 0.2303~[0.3247] | 581.2~[678.3] / 0.0749~[0.1111] |
| branching:8 steal:4 threads:16 weight:0 widen:16 | 273.0~[493.2] / 0.2485~[0.4232] | 564.1~[612.6] / 0.0659~[0.1634] |
| branching:8 steal:5 threads:16 weight:0 widen:250 | 311.9~[353.7] / 0.2403~[0.3078] | 527.0~[687.6] / 0.0483~[0.0866] |
| branching:8 steal:6 threads:16 weight:0 widen:250 | 260.2~[457.8] / 0.2749~[0.3800] | 597.2~[687.8] / 0.0658~[0.0871] |

```
bench/report.py --filter 'bm_fork_join_steal/threads:16/.*weight:0/' --cols shape \
    --metrics traversal_us,thread_cv --rounds 3 --markdown
```

16 threads, weight 64:

|  | shape 0 | shape 1 |
|---|---|---|
| branching:2 steal:0 threads:16 weight:64 widen:0 | 1300~[1449] / 0.1736~[0.2460] | 1567 / 0.0324~[0.0670] |
| branching:2 steal:1 threads:16 weight:64 widen:0 | 1371 / 0.1763~[0.2424] | 1564 / 0.0366~[0.0667] |
| branching:2 steal:2 threads:16 weight:64 widen:0 | 5759~[8838] / 2.09 | 6081 / 2.05 |
| branching:2 steal:3 threads:16 weight:64 widen:16 | 1428~[1612] / 0.2366~[0.3170] | 1637~[1771] / 0.0316~[0.1001] |
| branching:2 steal:4 threads:16 weight:64 widen:16 | 1395 / 0.2124~[0.3986] | 1562~[1707] / 0.0588~[0.1141] |
| branching:2 steal:5 threads:16 weight:64 widen:250 | 1391~[1519] / 0.1937~[0.3019] | 1741 / 0.0335~[0.0622] |
| branching:2 steal:6 threads:16 weight:64 widen:250 | 1406~[1552] / 0.1859~[0.3816] | 1602 / 0.0463~[0.0800] |
| branching:8 steal:0 threads:16 weight:64 widen:0 | 989.0~[1133] / 0.2060~[0.2461] | 1364~[1441] / 0.0257~[0.0638] |
| branching:8 steal:1 threads:16 weight:64 widen:0 | 1022~[1191] / 0.1752~[0.2144] | 1395 / 0.0285~[0.0731] |
| branching:8 steal:2 threads:16 weight:64 widen:0 | 3553~[3772] / 1.75 | 3709~[4005] / 1.61 |
| branching:8 steal:3 threads:16 weight:64 widen:16 | 1001~[1215] / 0.2175~[0.2933] | 1379~[1502] / 0.0323~[0.0947] |
| branching:8 steal:4 threads:16 weight:64 widen:16 | 987.8~[1493] / 0.2671~[0.3564] | 1502~[1616] / 0.0508~[0.0966] |
| branching:8 steal:5 threads:16 weight:64 widen:250 | 1157 / 0.2205~[0.2786] | 1442~[1521] / 0.0290~[0.0621] |
| branching:8 steal:6 threads:16 weight:64 widen:250 | 1091~[1162] / 0.2768~[0.3285] | 1463~[1600] / 0.0418~[0.0829] |

```
bench/report.py --filter 'bm_fork_join_steal/threads:16/.*weight:64/' --cols shape \
    --metrics traversal_us,thread_cv --rounds 3 --markdown
```

32 threads, weight 0:

|  | shape 0 | shape 1 |
|---|---|---|
| branching:2 steal:0 threads:32 weight:0 widen:0 | 1024 / 0.0761~[0.1292] | 1278~[1500] / 0.0480~[0.0558] |
| branching:2 steal:1 threads:32 weight:0 widen:0 | 953.6 / 0.0678~[0.1198] | 1317~[1476] / 0.0523~[0.0643] |
| branching:2 steal:2 threads:32 weight:0 widen:0 | 4881 / 2.03 | 4060~[4297] / 2.17 |
| branching:2 steal:3 threads:32 weight:0 widen:16 | 1068~[1464] / 0.0543~[0.1482] | 1718~[1857] / 0.0891~[0.1005] |
| branching:2 steal:4 threads:32 weight:0 widen:16 | 848.4 / 0.0918~[0.1687] | 1312 / 0.0746~[0.0938] |
| branching:2 steal:5 threads:32 weight:0 widen:250 | 1090~[1193] / 0.0649~[0.1450] | 1514~[1674] / 0.0468~[0.0560] |
| branching:2 steal:6 threads:32 weight:0 widen:250 | 874.6~[954.2] / 0.0967~[0.1662] | 1182~[1275] / 0.0531~[0.0649] |
| branching:8 steal:0 threads:32 weight:0 widen:0 | 883.7~[1138] / 0.1357~[0.1892] | 1382~[1543] / 0.0553~[0.0614] |
| branching:8 steal:1 threads:32 weight:0 widen:0 | 600.7~[883.6] / 0.1246~[0.1750] | 1290~[1414] / 0.0583~[0.0618] |
| branching:8 steal:2 threads:32 weight:0 widen:0 | 3338~[3610] / 2.16 | 3264~[3674] / 2.01 |
| branching:8 steal:3 threads:32 weight:0 widen:16 | 914.8~[1460] / 0.1114~[0.1879] | 1703~[1836] / 0.0722~[0.0806] |
| branching:8 steal:4 threads:32 weight:0 widen:16 | 616.9~[826.7] / 0.1762~[0.2900] | 1079~[1338] / 0.0544~[0.0788] |
| branching:8 steal:5 threads:32 weight:0 widen:250 | 678.7~[1085] / 0.1196~[0.1826] | 1510 / 0.0543~[0.0601] |
| branching:8 steal:6 threads:32 weight:0 widen:250 | 699.2~[1011] / 0.1770~[0.2810] | 1160~[1247] / 0.0557~[0.0586] |

```
bench/report.py --filter 'bm_fork_join_steal/threads:32/.*weight:0/' --cols shape \
    --metrics traversal_us,thread_cv --rounds 3 --markdown
```

32 threads, weight 64:

|  | shape 0 | shape 1 |
|---|---|---|
| branching:2 steal:0 threads:32 weight:64 widen:0 | 2159 / 0.0718~[0.1136] | 2626~[2828] / 0.0399~[0.0496] |
| branching:2 steal:1 threads:32 weight:64 widen:0 | 2172~[2389] / 0.0491~[0.0918] | 2744~[3006] / 0.0415~[0.0565] |
| branching:2 steal:2 threads:32 weight:64 widen:0 | 8653 / 2.09 | 8921 / 2.14 |
| branching:2 steal:3 threads:32 weight:64 widen:16 | 2550~[3011] / 0.0621~[0.1367] | 3609 / 0.0761~[0.1009] |
| branching:2 steal:4 threads:32 weight:64 widen:16 | 2224~[2356] / 0.0758~[0.1661] | 2718~[3010] / 0.0543~[0.0762] |
| branching:2 steal:5 threads:32 weight:64 widen:250 | 2502~[2627] / 0.0497~[0.0911] | 3090 / 0.0415~[0.0521] |
| branching:2 steal:6 threads:32 weight:64 widen:250 | 2152~[2356] / 0.0750~[0.1470] | 2676 / 0.0601~[0.0635] |
| branching:8 steal:0 threads:32 weight:64 widen:0 | 1948~[2286] / 0.0817~[0.1387] | 2586 / 0.0328~[0.0368] |
| branching:8 steal:1 threads:32 weight:64 widen:0 | 2076~[2232] / 0.0922~[0.1379] | 2758~[2897] / 0.0245~[0.0348] |
| branching:8 steal:2 threads:32 weight:64 widen:0 | 6126 / 1.79 | 6331 / 1.68 |
| branching:8 steal:3 threads:32 weight:64 widen:16 | 2218~[2591] / 0.1211~[0.1681] | 3276~[3698] / 0.0346~[0.0476] |
| branching:8 steal:4 threads:32 weight:64 widen:16 | 1523~[1809] / 0.1704~[0.2290] | 2673~[2848] / 0.0378~[0.0509] |
| branching:8 steal:5 threads:32 weight:64 widen:250 | 1984~[2248] / 0.1062~[0.1470] | 3008 / 0.0320~[0.0377] |
| branching:8 steal:6 threads:32 weight:64 widen:250 | 1934~[2441] / 0.1579~[0.1767] | 2457~[2614] / 0.0394~[0.0514] |

```
bench/report.py --filter 'bm_fork_join_steal/threads:32/.*weight:64/' --cols shape \
    --metrics traversal_us,thread_cv --rounds 3 --markdown
```

**Read the weight 64 tables first.** Many weight 0 cells vary by more than 5% between rounds because weight 0 nodes spend almost all their time in scheduler contention.

**250ns topology tiers (`steal 6`) win the most cells at 32 threads.** At weight 64 and 32 threads, `steal 6` runs 0.3% to 5.0% faster than the default in three of four cells (+1.9% in the fourth), and 2.2% to 10.3% slower at 16 threads. At weight 0, it runs 7.5% to 20.9% faster in all four 32-thread cells, and from 8.1% faster to 10.8% slower at 16 threads. Miss-counted tiers (`steal 4`, 16 misses) range from 30.2% faster to 10.1% slower across all cells. Local steals inside one core or L3 likely keep stolen branch data near the workers that execute it, though we have not measured that directly.

**A direct jump to all subtrees after a delay or miss count loses at 32 threads.** `steal 3` (16 misses) runs 13.9% to 37.4% slower than the default in all four weight-64 cells at 32 threads (up to 34.4% slower at weight 0), and from 0.5% faster to 10.2% slower at 16 threads. `steal 5` (250ns) runs 1.8% to 17.7% slower at weight 64 and 32 threads (up to 18.5% slower at weight 0).

**A steal mask of 0 costs 2.4x to 5.6x** over the default, with `thread_cv` of 1.61 to 2.17. Worker 0 alone would give `thread_cv` of 3.87 at 16 threads and 5.57 at 32 threads, so other workers still run part of the tree. Once worker 0 fills its 4096-entry subtree, `add` likely borrows free entries from other subtrees, whose owners then remove those joblets locally; we have not measured this directly.

**The all-subtree masked call (`steal 1`) ranges from 32.0% faster to 6.7% slower than the default.** It matches the default's semantics, except [a miss on its drain ends the call](#a-removal-limited-to-some-priorities), and fork-join workers empty their subtrees often.

## Fork join when a steal moves memory

**Result: on Zen+, topology tiers gain less on fork-join than on the task graph, and lose little.** With a 2MB to 32MB array, 250ns tiers range from 18.8% faster to 2.7% slower than the default. At 32MB, every policy except steal mask 0 stays within 8.3% of the default. As on [the task graph](#task-graph-when-a-steal-moves-memory), tier order produces the gain rather than the delay: a jump to all subtrees after 250ns matches the default, and a 4us wait loses. The M1 is not measured.

[The steal mask section](#fork-join-under-a-steal-mask) uses no payload memory. `bm_fork_join_steal_data` gives the tree a quicksort-style array: **the root owns `data_mb` megabytes, each child takes an equal cache-line-aligned slice of its parent's range, and each node writes every line in its slice on the fork half** (and writes nothing on join). A stolen child therefore pulls lines just written by its parent's core. Every tree level covers the whole array once, and siblings never share a cache line. During setup, workers touch pages in turn across both NUMA nodes; between traversals, nothing resets the array, so each run sees the cache state left by the previous frame. Sizes of 2MB, 8MB, and 32MB match the task graph row (32MB equals Zen+'s total L3), with `data_mb 0` as control. Runs use branching 2, one subtree per worker, weight 0, and no batch adds.

### Zen+: fork join steal data
<!-- machine: benchmark_zen_plus.md -->

`traversal_us` / `thread_cv`. Balanced:

|  | data_mb 0 | data_mb 2 | data_mb 8 | data_mb 32 |
|---|---|---|---|---|
| shape:0 steal:0 threads:16 widen:0 | 515.8~[551.7] / 0.3146 | 788.0~[874.2] / 0.1227~[0.2046] | 1756 / 0.2963~[0.3279] | 8725~[9767] / 0.2250~[0.2447] |
| shape:0 steal:0 threads:32 widen:0 | 1018~[1155] / 0.1280~[0.1361] | 1417 / 0.1209~[0.1471] | 3377 / 0.1537~[0.1677] | 11638~[12972] / 0.1346~[0.1576] |
| shape:0 steal:1 threads:16 widen:0 | 491.5~[526.0] / 0.3343~[0.3536] | 777.2~[816.8] / 0.1203~[0.1646] | 1827 / 0.2930~[0.3325] | 8671~[9804] / 0.2124~[0.2623] |
| shape:0 steal:1 threads:32 widen:0 | 883.2~[984.4] / 0.1063~[0.1182] | 1465~[1543] / 0.1108~[0.1258] | 3292 / 0.1597~[0.1729] | 11576~[13112] / 0.1418~[0.1688] |
| shape:0 steal:2 threads:16 widen:0 | 2044 / 2.03 | 2635 / 2.05 | 6689~[7760] / 2.24 | 35557~[41261] / 2.53~[2.67] |
| shape:0 steal:2 threads:32 widen:0 | 4417~[4927] / 2.04 | 6251 / 2.04 | 9650~[12673] / 2.21 | 44385 / 2.92 |
| shape:0 steal:5 threads:16 widen:250 | 458.5~[532.2] / 0.3930 | 803.7~[865.3] / 0.0896~[0.1717] | 1826~[2000] / 0.2958~[0.3475] | 8000~[9816] / 0.2056~[0.2505] |
| shape:0 steal:5 threads:32 widen:250 | 1067~[1295] / 0.1119~[0.1191] | 1517~[1636] / 0.0878~[0.1113] | 3288~[3537] / 0.1556~[0.1835] | 11832~[12884] / 0.1371~[0.1559] |
| shape:0 steal:6 threads:16 widen:250 | 498.0~[536.6] / 0.4286~[0.4834] | 781.9 / 0.1099~[0.1491] | 1684~[2116] / 0.3763~[0.4467] | 8352~[9765] / 0.2000~[0.2227] |
| shape:0 steal:6 threads:16 widen:1000 | 535.0~[597.2] / 0.5943~[0.6534] | 777.6~[854.0] / 0.1190~[0.1736] | 1702~[1976] / 0.4500~[0.4887] | 8309~[9768] / 0.1843~[0.2179] |
| shape:0 steal:6 threads:16 widen:4000 | 966.3~[1058] / 1.01~[1.09] | 776.0~[831.5] / 0.1244~[0.2385] | 1693~[2036] / 0.5873~[0.6769] | 9110~[10036] / 0.1505~[0.2141] |
| shape:0 steal:6 threads:32 widen:250 | 896.4~[1063] / 0.1479~[0.1722] | 1280~[1392] / 0.0983~[0.1741] | 2741~[3476] / 0.3705~[0.4101] | 11582~[12886] / 0.1518~[0.1697] |
| shape:0 steal:6 threads:32 widen:1000 | 925.4 / 0.1621~[0.1954] | 1322 / 0.1098~[0.1554] | 2856 / 0.3803~[0.4096] | 11642~[12692] / 0.1455~[0.1702] |
| shape:0 steal:6 threads:32 widen:4000 | 937.9~[1081] / 0.3398~[0.4655] | 1223~[1294] / 0.1299 | 2886~[3224] / 0.4733~[0.5369] | 11849~[12787] / 0.1500~[0.1910] |

```
bench/report.py --filter 'bm_fork_join_steal_data/.*shape:0/' --cols data_mb \
    --metrics traversal_us,thread_cv --rounds 3 --markdown
```

Unbalanced:

|  | data_mb 0 | data_mb 2 | data_mb 8 | data_mb 32 |
|---|---|---|---|---|
| shape:1 steal:0 threads:16 widen:0 | 608.9~[650.6] / 0.0534~[0.0796] | 773.7~[868.7] / 0.1001~[0.1155] | 1466~[1556] / 0.0707~[0.0923] | 4199~[4495] / 0.0670~[0.1062] |
| shape:1 steal:0 threads:32 widen:0 | 1393~[1549] / 0.0570~[0.0642] | 1579~[1790] / 0.0553~[0.0619] | 2382 / 0.0668~[0.0888] | 5706 / 0.1279~[0.1667] |
| shape:1 steal:1 threads:16 widen:0 | 655.2 / 0.0734~[0.0772] | 779.2~[843.9] / 0.0875~[0.1158] | 1490 / 0.0509~[0.0988] | 4187~[4416] / 0.0535~[0.1212] |
| shape:1 steal:1 threads:32 widen:0 | 1250~[1366] / 0.0472~[0.0559] | 1512~[1703] / 0.0601~[0.0752] | 2387 / 0.0701~[0.0828] | 5623 / 0.1506~[0.1723] |
| shape:1 steal:2 threads:16 widen:0 | 2398~[3326] / 2.08 | 2546 / 2.08 | 3553~[3736] / 2.07 | 8168 / 2.09 |
| shape:1 steal:2 threads:32 widen:0 | 3939~[4196] / 2.18 | 4323 / 2.17 | 5549 / 2.19 | 10797~[11381] / 2.17 |
| shape:1 steal:5 threads:16 widen:250 | 624.2~[657.9] / 0.0489~[0.0771] | 903.2~[971.1] / 0.0776~[0.1125] | 1548 / 0.0749~[0.0902] | 4296~[4529] / 0.0422~[0.1237] |
| shape:1 steal:5 threads:32 widen:250 | 1564~[1665] / 0.0626~[0.0737] | 1731~[1897] / 0.0586~[0.0777] | 2571~[2703] / 0.0531~[0.0791] | 5950 / 0.1230~[0.1769] |
| shape:1 steal:6 threads:16 widen:250 | 630.9~[692.3] / 0.0582~[0.0923] | 759.0~[887.7] / 0.1296~[0.1545] | 1505~[1673] / 0.0873~[0.1033] | 4256~[4546] / 0.0773~[0.1360] |
| shape:1 steal:6 threads:16 widen:1000 | 595.5~[768.2] / 0.0624~[0.1144] | 860.7~[984.4] / 0.1124~[0.1519] | 1586 / 0.0792~[0.0907] | 4354 / 0.0987~[0.1917] |
| shape:1 steal:6 threads:16 widen:4000 | 839.0~[954.0] / 0.9508 | 857.3~[1221] / 0.1432~[0.1699] | 1718 / 0.0839~[0.1151] | 4313~[4785] / 0.0996~[0.1807] |
| shape:1 steal:6 threads:32 widen:250 | 1231~[1321] / 0.0749~[0.0892] | 1406~[1514] / 0.0722~[0.0763] | 2178~[2388] / 0.0611~[0.1360] | 5620 / 0.2046~[0.2342] |
| shape:1 steal:6 threads:32 widen:1000 | 1265~[1375] / 0.0505~[0.0940] | 1498~[1713] / 0.0671~[0.1009] | 2183~[2328] / 0.0857~[0.1010] | 5516~[5806] / 0.1936~[0.2304] |
| shape:1 steal:6 threads:32 widen:4000 | 1421~[1687] / 0.1334~[0.1824] | 1754~[1887] / 0.0466~[0.1035] | 2350~[2552] / 0.0757~[0.0921] | 5661 / 0.2070~[0.2180] |

```
bench/report.py --filter 'bm_fork_join_steal_data/.*shape:1/' --cols data_mb \
    --metrics traversal_us,thread_cv --rounds 3 --markdown
```

**250ns tiers gain at 32 threads, most at 8MB on the balanced tree and 2MB on the unbalanced tree.** They run 9.7% and 18.8% faster than the default at 2MB and 8MB on the balanced tree, and 11.0% and 8.6% faster on the unbalanced tree. At 16 threads, they stay within 4.3% of the default across all array sizes. Across all buffered cells, 250ns tiers range from 18.8% faster to 2.7% slower than the default.

**At 32MB, every policy except steal mask 0 stays within 8.3% of the default** (from 8.3% faster to 4.4% slower). Because 32MB fills all L3 cache, DRAM traffic dominates regardless of steal policy.

**A delay alone does not help, as on the task graph.** A jump to all subtrees after 250ns ranges from 8.3% faster to 16.8% slower with an array. Tiers after 1us range from 15.4% faster to 11.2% slower, and after 4us from 14.6% faster to 17.2% slower. With no array at 16 threads, 4us tiers slow down by 87.3% and 37.8%, whereas 250ns tiers stay within 3.5% faster to 3.6% slower.

**A steal mask of 0 costs 1.9x to 4.1x with an array**, and drops on the unbalanced tree as the array grows (3.3x at 2MB down to 1.9x at 32MB at 16 threads). Its `thread_cv` of 2.04 to 2.92 shows that only a few workers execute the tree, for the same reason noted in the steal mask section.

## Fairness under a steal mask

**Result: on Zen+, no steal policy changes which joblets get served.** Coverage failure is 0 in every cell, and `task_cv` and `owner_cv` stay close to the default at `inflight` 1. At `inflight` 4 and 32 threads, topology tiers read `task_cv` of 2.80 to 2.89 against 2.50. Operation time stays within 10% of the default. The M1 is not measured.

`bm_fairness_steal` runs `bm_fairness_one_subtree` with one subtree per thread and swaps the removal call for the steal policies from [When a steal is limited to some subtrees](#task-graph-under-a-steal-mask) (defined in `bench/sources/bench_steal_policy.h`). Cells report `task_cv` / `owner_cv` / coverage failure / ns per op. This is the only fairness test where steal masks matter: worker 0 seeds the whole population, so every other worker must steal. `bm_fairness` and `bm_fairness_resident` seed every thread's subtree and almost never steal.

**There is no column for a steal mask of 0** because no worker other than worker 0 could reach the population, which would force starvation by design.

**A steal policy affects only the initial steals.** Because [the partition never heals](fairness.md#fairness-and-who-owns-the-population), each thief captures its `inflight` window, places it in its own subtree, and serves it locally thereafter. Policy choice only governs the first few steals.

### Zen+: fairness steal mask
<!-- machine: benchmark_zen_plus.md -->

|  | population 64 | population 2048 |
|---|---|---|
| inflight:1 steal:0 threads:16 widen:0 | 1.58 / 2.90 / 0 / 1.57 | 9.26~[10.55] / 3.74 / 0 / 1.50 |
| inflight:1 steal:0 threads:32 widen:0 | 0.9532 / 2.78 / 0 / 1.04 | 7.55 / 5.39 / 0 / 1.02~[1.15] |
| inflight:1 steal:1 threads:16 widen:0 | 1.59 / 2.90 / 0 / 1.60 | 9.47~[10.55] / 3.74 / 0 / 1.56 |
| inflight:1 steal:1 threads:32 widen:0 | 0.9552 / 2.78 / 0 / 1.06 | 7.21~[7.58] / 5.26 / 0 / 1.07~[1.19] |
| inflight:1 steal:3 threads:16 widen:16 | 1.58 / 2.90 / 0 / 1.59~[1.69] | 9.23~[10.56] / 3.74 / 0 / 1.54 |
| inflight:1 steal:3 threads:32 widen:16 | 0.9554 / 2.78 / 0 / 1.06 | 7.23~[7.76] / 5.29 / 0 / 1.05~[1.10] |
| inflight:1 steal:4 threads:16 widen:16 | 1.58~[1.74] / 2.90 / 0 / 1.66~[1.93] | 9.86~[10.55] / 3.78 / 0 / 1.59 |
| inflight:1 steal:4 threads:32 widen:16 | 0.9079~[1.18] / 2.27~[3.34] / 0 / 1.14~[1.73] | 7.23~[8.23] / 5.29 / 0 / 1.06~[1.46] |
| inflight:1 steal:5 threads:16 widen:250 | 1.58 / 2.90 / 0 / 1.58 | 9.21~[10.53] / 3.74 / 0 / 1.52~[1.63] |
| inflight:1 steal:5 threads:32 widen:250 | 0.9515 / 2.78 / 0 / 1.07 | 7.36 / 5.38 / 0 / 1.06 |
| inflight:1 steal:6 threads:16 widen:250 | 1.58 / 2.90 / 0 / 1.59 | 9.45 / 3.74 / 0 / 1.54 |
| inflight:1 steal:6 threads:32 widen:250 | 0.9521 / 2.78 / 0 / 1.07~[1.23] | 7.20~[7.58] / 5.30 / 0 / 1.05 |
| inflight:4 steal:0 threads:16 widen:0 | 0.0096~[0.0459] / 0 / 0 / 1.62 | 2.97~[3.45] / 3.30 / 0 / 1.19~[1.31] |
| inflight:4 steal:0 threads:32 widen:0 | - | 2.50~[3.70] / 4.15~[5.19] / 0 / 0.9306~[1.10] |
| inflight:4 steal:1 threads:16 widen:0 | 0.0374~[0.0758] / 0 / 0 / 1.67 | 2.81~[3.77] / 3.24~[3.43] / 0 / 1.20~[1.47] |
| inflight:4 steal:1 threads:32 widen:0 | - | 2.50 / 4.16 / 0 / 0.9776~[1.08] |
| inflight:4 steal:3 threads:16 widen:16 | 0.0238~[0.0747] / 0 / 0 / 1.63 | 3.21~[3.50] / 3.37 / 0 / 1.27 |
| inflight:4 steal:3 threads:32 widen:16 | - | 2.32~[2.72] / 3.98~[4.38] / 0 / 0.9910~[1.11] |
| inflight:4 steal:4 threads:16 widen:16 | 0.0487~[0.2285] / 0~[0.0884] / 0 / 1.71~[1.92] | 3.29~[4.44] / 3.38~[3.62] / 0 / 1.26~[1.49] |
| inflight:4 steal:4 threads:32 widen:16 | - | 2.89~[3.62] / 4.50~[5.11] / 0 / 1.00~[1.21] |
| inflight:4 steal:5 threads:16 widen:250 | 0.0322~[0.0501] / 0 / 0 / 1.67 | 3.06~[3.43] / 3.30 / 0 / 1.23~[1.33] |
| inflight:4 steal:5 threads:32 widen:250 | - | 2.38~[2.96] / 4.05~[4.65] / 0 / 0.9212~[1.06] |
| inflight:4 steal:6 threads:16 widen:250 | 0.0271~[0.2720] / 0 / 0 / 1.65~[1.86] | 3.93 / 3.53 / 0 / 1.35~[1.44] |
| inflight:4 steal:6 threads:32 widen:250 | - | 2.80~[3.22] / 4.50~[4.86] / 0 / 0.9637~[1.02] |

```
bench/report.py --filter 'bm_fairness_steal/' --cols population \
    --metrics task_cv,owner_cv,coverage_failure_pct,ns_per_op --rounds 3 --markdown
```

**Coverage failure is 0 in every cell.** At `inflight` 1, `task_cv` stays within 5% of the default and `owner_cv` stays within 0.04 in every column, except miss-counted tiers at population 64 and 32 threads where rounds disagree. The partition matches [the ownership section](fairness.md#zen-ownership).

**At `inflight` 4, population 2048, and 32 threads, both tier policies widen the partition**: `task_cv` reads 2.89 and 2.80 against 2.50, and `owner_cv` reads 4.50 and 4.50 against 4.15. A tier directs a thief to its own core and L3 first, where another thief may already hold items; we have not measured this cause directly.

**Operation time stays within 10% of the default, with sign dependent on thread count.** At 16 threads, untimed masked policies read 1.20ns to 1.71ns against 1.19ns to 1.62ns, and timed policies stay within 12.3% of the default. At 32 threads, masked policies read 1.05ns to 1.14ns against 1.02ns to 1.04ns at `inflight` 1, and 0.921ns to 1.00ns against 0.931ns at `inflight` 4. **At 1ns to 1.7ns per op**, a 0.1ns shift can come from loop code generation as much as from policy behavior.

## Fairness when the work owns memory

**Result: on Zen+, per-joblet memory buffers do not change who gets served, and topology tiers match the default.** Coverage failure is 0 in every cell. With a buffer, 250ns tiers range from 1.7% faster to 8.1% slower than the default at 16 threads, and 0.0% to 3.8% slower at 32 threads. The all-subtree masked call ranges from 0.6% faster to 31.0% slower and is the slowest policy at 4KB per joblet. The M1 is not measured.

`bm_fairness_steal_data` extends [`bm_fairness_steal`](#fairness-under-a-steal-mask) so **each joblet owns a `joblet_kb` buffer and each dispatch writes every cache line of it**. Worker 0 writes all buffers during setup, so initial steals pull lines from worker 0's core. At 4KB and 16KB per joblet, total memory is 256KB and 1MB at population 64, and 8MB and 32MB at population 2048. **One untouched guard page separates adjacent buffers** so memory layout does not dominate time; see [steal_order_policies.md](../details/steal_order_policies.md#page-separation-between-per-worker-buffers). `joblet_kb 0` is the control. Cells report `task_cv` / coverage failure / ns per op.

**A steal policy still affects only the initial steals.** Because [the partition never heals](fairness.md#fairness-and-who-owns-the-population), each thief keeps its captured buffers hot in its own cache after startup.

### Zen+: fairness steal data
<!-- machine: benchmark_zen_plus.md -->

Population 64:

|  | joblet_kb 0 | joblet_kb 4 | joblet_kb 16 |
|---|---|---|---|
| inflight:1 population:64 steal:0 threads:16 widen:0 | 1.59 / 0 / 1.57 | 1.71 / 0 / 3.55~[3.80] | 1.74 / 0 / 9.27~[10.01] |
| inflight:1 population:64 steal:0 threads:32 widen:0 | 0.9531 / 0 / 1.03~[1.19] | 0.9831 / 0 / 2.94~[3.39] | 0.9844 / 0 / 10.88~[11.75] |
| inflight:1 population:64 steal:1 threads:16 widen:0 | 1.57 / 0 / 1.59~[1.70] | 1.69 / 0 / 4.48~[4.77] | 1.72 / 0 / 11.74~[12.66] |
| inflight:1 population:64 steal:1 threads:32 widen:0 | 0.9555 / 0 / 1.06~[1.17] | 0.9684 / 0 / 3.85~[4.32] | 0.9817 / 0 / 11.42~[13.27] |
| inflight:1 population:64 steal:5 threads:16 widen:250 | 1.58 / 0 / 1.58 | 1.71 / 0 / 3.63~[3.84] | 1.73 / 0 / 9.33~[10.04] |
| inflight:1 population:64 steal:5 threads:32 widen:250 | 0.9519 / 0 / 1.06~[1.21] | 0.9823 / 0 / 2.99~[3.47] | 0.9835 / 0 / 10.97~[12.11] |
| inflight:1 population:64 steal:6 threads:16 widen:250 | 1.58 / 0 / 1.59 | 1.71 / 0 / 3.63~[3.86] | 1.74 / 0 / 9.36~[10.11] |
| inflight:1 population:64 steal:6 threads:16 widen:1000 | 1.58 / 0 / 1.59 | 1.71 / 0 / 3.62~[3.95] | 1.74 / 0 / 9.37~[10.04] |
| inflight:1 population:64 steal:6 threads:16 widen:4000 | 1.58~[1.71] / 0 / 1.62~[1.83] | 1.71 / 0 / 3.61~[3.88] | 1.74 / 0 / 9.43~[10.10] |
| inflight:1 population:64 steal:6 threads:32 widen:250 | 0.9516 / 0 / 1.06~[1.18] | 0.9823 / 0 / 2.97~[3.43] | 0.9831 / 0 / 10.97~[12.29] |
| inflight:1 population:64 steal:6 threads:32 widen:1000 | 0.9809 / 0 / 1.11~[1.20] | 0.9826 / 0 / 3.01~[3.41] | 0.9832 / 0 / 10.97~[12.64] |
| inflight:1 population:64 steal:6 threads:32 widen:4000 | 1.05 / 0 / 1.23~[1.47] | 0.9961 / 0 / 3.16~[3.81] | 0.9829 / 0 / 11.04~[12.25] |
| inflight:4 population:64 steal:0 threads:16 widen:0 | 0.0558~[0.1071] / 0 / 1.59 | 0.0399~[0.1626] / 0 / 3.56~[3.88] | 0.0824~[0.1183] / 0 / 16.95 |
| inflight:4 population:64 steal:1 threads:16 widen:0 | 0.0175~[0.1002] / 0 / 1.63 | 0.0127~[0.1755] / 0 / 4.41~[4.89] | 0.1031~[0.1132] / 0 / 17.56 |
| inflight:4 population:64 steal:5 threads:16 widen:250 | 0.0336~[0.1036] / 0 / 1.63 | 0.0108~[0.2485] / 0 / 3.57~[4.04] | 0.0653~[0.1126] / 0 / 16.80~[17.75] |
| inflight:4 population:64 steal:6 threads:16 widen:250 | 0.0510~[0.3925] / 0 / 1.62~[2.06] | 0.1538~[0.2077] / 0 / 3.85~[4.05] | 0.0976~[0.1283] / 0 / 17.18 |
| inflight:4 population:64 steal:6 threads:16 widen:1000 | 0.0508~[0.0615] / 0 / 1.62 | 0.0430~[0.1657] / 0 / 3.66~[3.87] | 0.0714~[0.1523] / 0 / 17.05~[18.56] |
| inflight:4 population:64 steal:6 threads:16 widen:4000 | 0.0643~[0.1118] / 0 / 1.67 | 0.1356~[0.2593] / 0 / 3.81~[4.05] | 0.1084~[0.1753] / 0 / 17.57~[19.11] |

```
bench/report.py --filter 'bm_fairness_steal_data/.*population:64/' --cols joblet_kb \
    --metrics task_cv,coverage_failure_pct,ns_per_op --rounds 3 --markdown
```

Population 2048:

|  | joblet_kb 0 | joblet_kb 4 | joblet_kb 16 |
|---|---|---|---|
| inflight:1 population:2048 steal:0 threads:16 widen:0 | 9.22~[9.92] / 0 / 1.51~[1.60] | 11.26 / 0 / 3.68~[4.21] | 11.57 / 0 / 9.88~[10.49] |
| inflight:1 population:2048 steal:0 threads:32 widen:0 | 7.43 / 0 / 1.03~[1.12] | 7.68~[8.09] / 0 / 3.19~[3.58] | 7.98 / 0 / 11.37~[12.10] |
| inflight:1 population:2048 steal:1 threads:16 widen:0 | 9.25~[10.54] / 0 / 1.49~[1.65] | 11.28 / 0 / 4.69~[5.00] | 11.43 / 0 / 12.42~[13.44] |
| inflight:1 population:2048 steal:1 threads:32 widen:0 | 7.57 / 0 / 1.05~[1.15] | 7.38~[7.89] / 0 / 3.91~[4.33] | 7.93 / 0 / 11.69 |
| inflight:1 population:2048 steal:5 threads:16 widen:250 | 9.87~[10.54] / 0 / 1.53~[1.63] | 11.44 / 0 / 3.79~[4.14] | 11.57 / 0 / 9.63~[10.71] |
| inflight:1 population:2048 steal:5 threads:32 widen:250 | 7.38 / 0 / 1.05 | 7.98 / 0 / 3.12~[3.31] | 7.98 / 0 / 11.27 |
| inflight:1 population:2048 steal:6 threads:16 widen:250 | 9.24~[10.52] / 0 / 1.49~[1.64] | 10.95 / 0 / 3.94~[4.26] | 11.49 / 0 / 10.27~[11.37] |
| inflight:1 population:2048 steal:6 threads:16 widen:1000 | 9.21~[10.55] / 0 / 1.52~[1.62] | 11.40 / 0 / 3.85~[4.07] | 11.53 / 0 / 10.04~[11.37] |
| inflight:1 population:2048 steal:6 threads:16 widen:4000 | 10.06 / 0 / 1.59~[1.84] | 11.49 / 0 / 4.08~[4.39] | 11.52 / 0 / 9.97~[11.55] |
| inflight:1 population:2048 steal:6 threads:32 widen:250 | 7.18 / 0 / 1.03 | 7.69 / 0 / 3.31~[3.58] | 7.89 / 0 / 11.48 |
| inflight:1 population:2048 steal:6 threads:32 widen:1000 | 7.16 / 0 / 1.06 | 7.54 / 0 / 3.25~[3.61] | 7.76 / 0 / 11.51 |
| inflight:1 population:2048 steal:6 threads:32 widen:4000 | 6.82~[7.65] / 0 / 1.09~[1.33] | 7.68 / 0 / 3.32~[3.83] | 7.88 / 0 / 11.55 |
| inflight:4 population:2048 steal:0 threads:16 widen:0 | 3.09~[4.06] / 0 / 1.17~[1.37] | 5.50 / 0 / 3.89~[4.25] | 5.39 / 0 / 17.75 |
| inflight:4 population:2048 steal:0 threads:32 widen:0 | 2.52~[2.82] / 0 / 0.9201~[1.02] | 3.74 / 0 / 3.85~[4.16] | 3.68 / 0 / 16.28~[17.47] |
| inflight:4 population:2048 steal:1 threads:16 widen:0 | 2.60~[3.18] / 0 / 1.17~[1.30] | 5.22~[5.58] / 0 / 4.75~[5.16] | 5.30 / 0 / 17.65~[18.73] |
| inflight:4 population:2048 steal:1 threads:32 widen:0 | 2.49~[3.41] / 0 / 0.9860~[1.05] | 3.58 / 0 / 4.19~[4.45] | 3.60~[3.82] / 0 / 16.31~[17.98] |
| inflight:4 population:2048 steal:5 threads:16 widen:250 | 3.01~[3.53] / 0 / 1.20~[1.34] | 5.45 / 0 / 4.01~[4.36] | 5.19~[5.54] / 0 / 18.04 |
| inflight:4 population:2048 steal:5 threads:32 widen:250 | 2.29~[2.52] / 0 / 0.9330 | 3.75 / 0 / 3.83~[4.09] | 3.75 / 0 / 16.22~[17.56] |
| inflight:4 population:2048 steal:6 threads:16 widen:250 | 3.47~[4.13] / 0 / 1.30~[1.41] | 5.37 / 0 / 3.94~[4.49] | 5.11~[5.59] / 0 / 17.45~[18.46] |
| inflight:4 population:2048 steal:6 threads:16 widen:1000 | 3.84~[4.51] / 0 / 1.37~[1.45] | 5.52 / 0 / 3.93~[4.30] | 5.26 / 0 / 17.52 |
| inflight:4 population:2048 steal:6 threads:16 widen:4000 | 3.65~[3.85] / 0 / 1.35 | 5.49 / 0 / 4.19 | 5.37 / 0 / 17.49~[18.39] |
| inflight:4 population:2048 steal:6 threads:32 widen:250 | 2.82~[3.19] / 0 / 0.9697~[1.03] | 3.63 / 0 / 3.97~[4.22] | 3.70 / 0 / 16.28~[17.44] |
| inflight:4 population:2048 steal:6 threads:32 widen:1000 | 3.09~[3.30] / 0 / 0.9829~[1.07] | 3.71 / 0 / 3.91~[4.30] | 3.74 / 0 / 16.33~[17.19] |
| inflight:4 population:2048 steal:6 threads:32 widen:4000 | 3.21~[3.42] / 0 / 1.01 | 3.70 / 0 / 3.96~[4.48] | 3.65 / 0 / 16.34 |

```
bench/report.py --filter 'bm_fairness_steal_data/.*population:2048/' --cols joblet_kb \
    --metrics task_cv,coverage_failure_pct,ns_per_op --rounds 3 --markdown
```

**Coverage failure is 0 in every cell.** `task_cv` rises when a buffer is present: at 16 threads and `inflight` 1, it moves from 1.58-1.63 to 1.69-1.74 at population 64, and from 8.70-9.97 to 10.46-11.57 at population 2048.

**Rounds are consistent when a buffer is present.** Only 15 of 84 buffered cells vary by more than 5%, with a maximum spread of 13.6%.

**Topology tiers match the default with a buffer.** At 250ns, tiers range from 1.7% faster to 8.1% slower at 16 threads, and 0.0% to 3.8% slower at 32 threads. At 4us, they range from 1.9% faster to 8.0% slower. A jump to every subtree after 250ns stays within 0.4% faster to 3.1% slower.

**The all-subtree masked call ranges from 0.6% faster to 31.0% slower than the default with a buffer.** At 4KB per joblet it is the slowest policy, 8.8% to 31.0% slower. Without a buffer, it stays within 1.3% faster to 2.5% slower at 16 threads, and 1.9% to 7.2% slower at 32 threads. Because topology tiers call the same masked primitive without this loss, the penalty belongs to immediate steals; we have not measured the exact cause.
