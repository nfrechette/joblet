# Benchmarks

Scripts in `bench/` run, check, and package benchmark suites.

## Showcase scripts

Use `showcase_collect.py` and `showcase_html.py` to measure only the numbers for the interactive HTML showcase and combine results from one or more machines.

### 1. Collect numbers on one machine

Build the benchmark binary with the oneTBB comparison arm enabled:

```sh
python3 make.py -build -bench -compare_tbb -config release
```

On Windows with `clang-cl` at x86-64-v3, pass `-isa v3 -compiler vs2026-clang` to `make.py`.

Run `showcase_collect.py` from the repository root:

```sh
python3 bench/showcase_collect.py showcase_m1_max.zip --label "M1 Max (8T)" --rounds 3
```

`showcase_collect.py` runs seven interleaved queries through `report.py` (`steady`, `handoff`, `occupancy`, `oversubscription`, `task_graph`, `wide_graph`, `fork_join`) and writes `manifest.json` and `rounds/*.json` into the `.zip` archive.

Options:
- `--rounds N`: Interleaved rounds for each query (default: `3`).
- `--label TEXT`: Short display label for the machine toggle button (default: CPU brand string).
- `--binary PATH`: Path to `joblet_bench` (default: `report.py` default).
- `--device [ID]`: Measure a connected iOS or Android device instead of the host.
- `--app PATH`: Path to the device app bundle or executable.
- `--dry-run`: Print the seven benchmark filters and exit.

### 2. Generate the HTML showcase

Place one `.zip` file for each machine in a folder, then run `showcase_html.py`:

```sh
python3 bench/showcase_html.py ./zips --out showcase.html
```

Options:
- `--out PATH`: Output HTML file path (default: `showcase.html`).

`showcase_html.py` reads `manifest.json` from every `*.zip` file in `<zips_dir>` and writes a standalone interactive HTML file with a toggle button for each machine.

## Other benchmark tools

- `report.py`: Run a filtered benchmark subset across interleaved rounds and print a table.
- `regen.py`: Re-measure the tables in `docs/benchmarks/` for the current host.
- `machine_pass.py`: Run a full pass on a machine without a platform document and save raw JSON reports.
