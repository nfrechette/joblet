# Single Bit Reservation and Acquire Memory Order

Removal, free-slot allocation, batch add, bulk steal, and eviction each reserve entries with a `fetch_and` that clears one or more bits. The thread that observes a bit set in the returned mask owns that entry.

## Why `fetch_and` instead of CAS

Compared to CAS on the whole word, `fetch_and` ignores unrelated updates to the other 63 bits:

* On AArch64 with LSE, `fetch_and` compiles to a single `ldclra` instruction with no retry loop.
* On x86-64, a `fetch_and` that reads the full return value compiles to a `lock cmpxchg` loop. A `lock btr` variant was measured and lost because the carry-flag check slows the uncontended path; see [lock_bts_btr_reservation.md](../graveyard/lock_bts_btr_reservation.md).
* On a win, `old_mask == bit` means the leaf is now empty. Pass this result as a `bool` and do not recompute the new mask, which saves one instruction on each hot path.
* On a loss, the returned mask already holds the cleared bit, so the scan retries without a second load.
* ABA cannot occur: only the current owner can release the entry and set the bit again.

## Why every reservation uses `acquire` and not `acq_rel`

All five reservation sites previously used `memory_order_acq_rel` and now use `memory_order_acquire`. Clears and restores keep their previous memory orders.

**Only the acquire half is necessary; the release half pairs with nothing.** A thread that wins a reservation immediately accesses the entry: a removal reads the joblet pointer that an add stored before its release publish, and an add overwrites a pointer that the previous owner read before the release that freed the entry. Both releases are the `fetch_add` in [owned bit publish](descent_and_tail_calls.md#owned-bit-publish). Other reservations can land on the word in between, and synchronization still holds: in C++20, a release sequence includes the release and every subsequent read-modify-write on that word regardless of its memory order, so an acquire that reads any value in the sequence synchronizes with the release. A release on the reservation would publish this thread's earlier writes to later readers of the mask, which no reader needs: clears inspect only bits, and the next owner synchronizes through a separate release (publish or free).

**Clears keep `acq_rel` because weakening them is unmeasured.** The proof in [unconditional parent writes](work_mask_invariant.md#unconditional-parent-writes) relies on the clear's acquire and the modification order of one word, not its release. Because clears sit off the paths measured here, they stay `acq_rel` until measured.

## Measurements

**Removing the release avoids a store-buffer drain on AArch64.** A release read-modify-write (`ldclral`) waits for all older stores of this thread to drain (the prior add's publish, the joblet pointer store, and context updates). `ldclra` does not wait. Best of five or six alternated rounds on the M1 Max:

| row | `acq_rel` | `acquire` | change |
| --- | ---: | ---: | ---: |
| `bm_add_remove_pair/resident:0` | 21.44ns | 18.84ns | **-12.1%** |
| `bm_add_remove_pair/resident:63` | 14.91ns | 13.16ns | **-11.7%** |
| `bm_scaling_local`, weight 0, 40 cells | -- | -- | **-10.6% to -18.4%** |
| `bm_priority_mix`, mix 0, 8 cells | -- | -- | **-11.1% to -11.7%** |
| `bm_scaling_local`, weight above 0, 16 cells | -- | -- | -1.9% to +1.6% |
| `bm_add`, four priorities | 7.20ns to 7.24ns | 7.14ns to 7.18ns | -0.8% to -1.1% |
| `bm_remove_hit`, four priorities, best of 12 | 9.50ns to 9.93ns | 9.52ns to 9.83ns | -1.8% to +0.4% |
| `bm_remove_miss` | 5.76ns | 5.76ns | 0.0% |
| `bm_remove_steal` | 13.65ns | 13.45ns | -1.5% |

`bm_scaling_local` improves equally from 1 to 8 threads, which confirms a per-operation saving rather than a contention effect. Non-zero weights place caller work between operations, which drains the store buffer before the reservation, so those cells stay flat. `low` gains the most (-17.1% to -18.4% vs -10.6% to -12.7% for the other three priorities), with no known explanation.

On `bm_priority_mix`, mix 0 (all `normal`) gains 11.1% to 11.7%, while mix 1 and mix 2 gain 1.0% to 2.5% at 1 thread and 5 to 8 threads because root-mask traffic dominates. On x86-64, every locked instruction is a full barrier regardless of C++ memory order, so Zen+ codegen does not change.

`bm_remove_hit` stays unchanged across 12 processes per arm, and `bm_counters_drain` matches within 0.34% in cycles with identical `INST_ALL`. An earlier per-process slow mode disappeared after the drain split (0 of 116 processes).
