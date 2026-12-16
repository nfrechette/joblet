# Measure a new machine into an archive

These instructions measure the benchmark tables on a machine that has no platform document. The
result is a compressed archive that holds every table, the raw JSON of every run, the evidence of
what was measured, and a `FINDINGS.md` that says what the numbers mean. The two iPad archives,
`ipad_a10x_bench_2026-10-27.tar.gz` and `ipad_a10x_bench_2026-10-28.tar.gz`, came from this procedure.

An archive is not a platform document. Do not copy its numbers into `docs/benchmarks/`. A table there
comes from `bench/regen.py`, and `regen.py` refuses a machine that no platform document describes.

## The files

| File in `bench/` | What it does |
|---|---|
| `machine_pass.py` | Runs the tables on this host or on a connected iOS or Android device, keeps every raw report, and packs the archive |
| `compare_passes.py` | Compares two passes cell by cell, with the rival arms as the control |
| `machine_pass.md` | These instructions |

`machine_pass.py` reads the table commands out of an existing platform document and runs them with
the `regen.py` protocol:

- It runs round one of every table before round two of any table. So the range of a cell covers the
  whole pass and not two minutes.
- Each round interleaves the arms of its table.
- At the end, it prints every table from its rounds file.
- It does not run a command that needs an arm this build lacks, and it says so in the log.
- It does not run a command that reads another binary (`wc_ref`).
- It stops the pass if the machine sleeps during a round.

## 1. Prepare the machine

1. Clone the tree and get every submodule. The comparison arms need `external/work_contract`,
   `external/buildingcpp_include` and `external/onetbb`:

   ```sh
   git submodule update --init --recursive
   ```

2. Install Python 3, CMake and a C++20 compiler.
3. For an iOS device:
   - Install Xcode, not only the Command Line Tools.
   - Get the team ID of a development signing identity.
   - Connect the device, pair it, and turn on Developer Mode.
   - If `xcode-select -p` names the Command Line Tools, set this for each shell:

     ```sh
     export DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer
     ```

4. For an Android device:
   - Install the platform tools and the NDK, for example
     `brew install --cask android-platform-tools android-ndk`.
   - Turn on USB debugging and accept the host's key on the device.
5. Close the other applications. Connect the machine to power.

## 2. Choose the tables to borrow

The tables come from one platform document. Each document's commands name thread counts and
priorities for its own machine. Choose the document whose thread counts this machine can reach:

| Document | Thread counts in its commands | Use it for |
|---|---|---|
| `docs/benchmark_m1_max.md` (the default) | up to 8 | an arm64 machine, or any machine with 8 cores or fewer |
| `docs/benchmark_zen_plus.md` | up to 32 | an x86-64 machine with many cores |

The suite registers thread counts up to the number of logical CPUs of the machine. A command that
asks for more threads than that measures nothing. The log then says "wrote no report" or "produced no
JSON" for that table, and the other tables continue. The iPad pass lost table 28 this way, because
that table asks for `threads:8` and the iPad has 3 cores.

To see the commands before you run them:

```sh
python3 bench/regen.py --document docs/benchmark_m1_max.md --list
```

## 3. Build

On a host, build the benchmark with both comparison arms:

```sh
python3 make.py -build -bench -compare_wc -compare_tbb -config release
```

- On x86-64, add `-isa v3` to compare with the Zen+ tables, which declare v3. The tables stamp the
  level that the binary holds, so an archive always shows the level it was measured at.
- On Windows, add `-compiler vs2026-clang`. The Work Contracts arm does not build with MSVC's own
  frontend.

For an iOS device, build the app:

```sh
python3 make.py -compiler ios -bench -compare_wc -compare_tbb -build -ios_team <team ID>
```

For an Android device, build the executable:

```sh
python3 make.py -compiler android -bench -compare_wc -compare_tbb -build
```

That builds the NDK default, `armv8-a`, which calls a helper for each atomic and takes the relaxed
priority walk. To measure the build that a caller gets on a newer minimum specification, add
`-android_arch armv8.2-a+rcpc` or `-android_arch armv9.2-a`. The binary then refuses to run on an
ARMv8.0 core. Each table prints the target and the walk on its stamp line, for example
`arm: armv9+lse+rcpc   relaxed walk: 0`, so check that line before the pass.

Then record the commit that you build. If the tree has changes, the pass keeps them in
`evidence/uncommitted.patch`.

## 4. Run a smoke pass

A smoke pass shows that the build, the device and the driver work. It takes a few minutes, and its
numbers are not quotable:

```sh
python3 bench/machine_pass.py /tmp/smoke --rounds 1 --limit 3
```

For a device, add `--device`. With one device connected, `--device` alone selects it. With more than
one, give the UDID: `--device <UDID>`.

Read `/tmp/smoke/pass.log`. Each step must say `exit 0`, and `/tmp/smoke/tables.md` must hold three
tables. Then delete `/tmp/smoke`.

## 5. Run the full pass

Name the output folder after the machine and the date, because that name becomes the top folder of
the archive. Do not let the host sleep during the pass:

```sh
caffeinate -dimsu python3 bench/machine_pass.py <machine>_bench_<date> --rounds 2 --archive <machine>_bench_<date>.tar.gz
```

- On Linux, use `systemd-inhibit --what=idle:sleep` in place of `caffeinate -dimsu`.
- On Windows, set the power plan so that the machine does not sleep, then run the command without the
  prefix.
- For a device, add `--device`. Unlock the device and keep the app in front for the whole pass. The
  app keeps the screen on. A locked screen or another app in front suspends it, and the pass stops at
  that round. On Android, set a long screen timeout and keep the screen on. A phone suspends with
  the screen off even while `adb` runs the executable, and the pass stops at that round.
- To borrow the Zen+ tables, add `--document docs/benchmark_zen_plus.md`. To run its sentinel
  command before each round, add `--sentinel`. A sentinel that asks for 32 threads fails on a smaller
  machine. The pass continues, but the sentinel gives no information.

**Rounds.** The documents ask for 3 rounds. `--rounds 2` takes two thirds of the time, and a cell is
then the best of two windows. Omit `--rounds` to use each command's own count. Say in `FINDINGS.md`
which count you used.

**Duration.** On the iPad (3 cores), 55 tables at 2 rounds took 77 minutes. A machine with more cores
runs more thread counts, so expect more time. The log prints the time of each step, so the first
round tells you the time of the whole pass.

To run only some questions, give `--section <regex>`. It matches the question headings, the same as
`regen.py --section`.

## 6. Check the pass

1. Read the end of `pass.log`. It gives the number of failed steps and the reason for each one.
   - "wrote no report" or "produced no JSON": the filter asks for a point that this machine does not
     register. Usually this is a thread count. Record it in `FINDINGS.md`.
   - "REFUSED": the machine or the device stopped during a round. The pass stopped. Run it again.
   - "skipped, needs the ... arm": the build lacks a comparison arm. Build again with both switches.
2. For a device, the guard of each raw report must read zero sleep and zero deactivations:

   ```sh
   grep -h -A3 '"guard"' <machine>_bench_<date>/raw/*.json | grep -E 'slept|deactivations' | sort | uniq -c
   ```

3. Look for `~` in `tables.md`. A `~` marks a cell whose rounds disagree by more than 5%. Read that
   cell as a range.

## 7. Compare with an earlier pass (optional)

Use this to measure a library change on the same machine, as the second iPad pass did. Extract the
earlier archive into a new, empty folder, then compare the two rounds folders:

```sh
mkdir earlier && tar -xzf <earlier archive>.tar.gz -C earlier
python3 bench/compare_passes.py earlier/<earlier folder>/rounds <machine>_bench_<date>/rounds <machine>_bench_<date>/compare_with_<earlier date>.tsv
```

The summary prints the joblet cells and the rival cells separately. The rival cells are the control:

- If the rival median is near 0%, the two sessions compare. A change in joblet is then a result of the
  library.
- If the rival cells moved, the machine state changed between the passes. Do not attribute a joblet
  change to the library.

The TSV holds every cell. Positive is better for the new pass. The summary leaves out the `*_cv`
spreads and the coverage figures, because they are near zero and their ratios are noise.

## 8. Write FINDINGS.md

Write `FINDINGS.md` in the output folder, beside `tables.md`. Use the iPad archives as the model.
They hold these sections:

1. **The machine.** The model, the CPU, the cores, the memory, the line size, the OS, the build
   command, the commit and the stamp line that the tables print. For an Apple device, also say what
   the compiler assumes about the CPU. The iOS arm64 target, for example, has no LSE and no RCpc.
   The same applies to Android: the NDK targets plain `armv8-a`, so it assumes no RCpc either,
   unless the build gave `-android_arch`. The stamp line says which target the pass measured.
2. **How the pass ran.** The document that the tables came from, the rounds, the failed tables and
   why, the guard result, and the questions that this procedure cannot measure: the `wc_ref` row and
   the `-counters` and `-cascade_stats` tables.
3. **The result in one table.** One row for each question: the result on this machine, and whether
   it agrees with the conclusion of the M1 and Zen+ subsections in `docs/benchmarks/`.
4. **One section for each group of questions**, with the tables that carry the result. Compare
   conclusions with the other machines, and do not compare their digits. The contract in
   `docs/benchmark.md` gives the reason.
5. **What this machine says about joblet.** A short list of findings.
6. **What is in this archive.** A table of the files.

To have Claude Code write it, give it the output folder and ask for a `FINDINGS.md` in the form of
the iPad archives. Then check each number against `tables.md`.

## 9. Pack the archive

`--archive` packs the output folder at the end of the pass. Pack it again after you add
`FINDINGS.md` and any comparison:

```sh
tar -czf <machine>_bench_<date>.tar.gz <machine>_bench_<date>
```

The archive holds:

| Path | What it is |
|---|---|
| `FINDINGS.md` | What the numbers say, which you write in step 8 |
| `tables.md`, `tables/` | Every table as `report.py` printed it, with its source line and its command |
| `raw/` | The raw Google Benchmark JSON of every run, with its arguments and, for a device, its guard |
| `rounds/` | The rounds file of each table. `report.py --rounds 0 --rounds-file` prints the table again |
| `pass.log` | The time and the exit code of each step |
| `machine_pass.py` | The driver that ran the pass |
| `evidence/` | `source_state.txt`, `uncommitted.patch`, `benchmark_list.txt`, and `host_info.txt` or `device_info.txt` |
| `compare_with_<date>.tsv` | Only if you did step 7 |
