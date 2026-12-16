# Boost Leaf Entries Before Spill Lists on Every Call

## Purpose

`boost_n` shares one per-priority budget across leaf entries and spill lists. Previously, `boost_n` always ran leaf entries first and gave the remainder to spill lists. On M1, the overflow row reached every spilled joblet because the stream moved spilled joblets into entries, so entries-first appeared sufficient.

## Why Entries First Starves Spill Lists

On Zen+, a full-tree stream that overflows its own subtree starved the spill lists. Each removal seats the highest-priority spilled joblet of its own subtree. Subtrees with no higher-priority spilled work seat the starved priority. Those joblets move back and forth between entries and spill lists while they hold more entries than the boost budget. The spill-list pass then receives zero budget on every call. That starves lower-priority joblets in subtrees whose spill lists stay busy with higher priorities.

At budget 16 and 31 workers, the spilled pass raised zero `low` joblets in 2.8s. It reached only 10% to 50% of `low` joblets across 14 processes. At budget 256, 4 of 14 processes reached only 31% to 65%.

## Replacement and Cost

The library now boosts spill lists first once every `k_boost_spilled_first_period` calls (default 4). We also tested 1 call in 2, which cost more on overflow. At 1 in 4, overflow reaches 90% of its joblets in 600ms at 31 workers (vs 96% before) and costs the stream 4% to 5% at 31 workers. See [boost.md](../details/boost.md#entry-order-walk-and-spilled-first-turns).

## Conditions to Reconsider

If removal seats the highest-priority spilled joblet across the whole tree instead of the local subtree, lower-priority joblets stop reentry while higher-priority work waits elsewhere. That changes the removal path, which `boost_n` does not touch.
