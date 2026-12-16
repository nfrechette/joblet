#!/usr/bin/env python3

# Copyright Nicholas Frechette

"""Run a subset of the benchmark suite and print the results as a table.

Every table in the benchmark documents has a recorded bench/report.py command so anyone can
reproduce it. This script groups Google Benchmark sweep rows on one or more argument axes and
extracts user counters into columns.

Use --rounds to run the whole filter multiple times in one session so arms interleave against each
other. Separate sessions drift with temperature and system load. By default the script reads
best_ns_per_op and reports the best round per cell: minimum for times, maximum for throughput
metrics in HIGHER_IS_BETTER. The header names the statistic for each metric.

The header also prints the machine identity and binary ISA level so a table pasted into the wrong
document stays visible. If the machine sleeps during or between rounds, the script refuses to print
the table (see sleep_guard.py).

Use --device to run on a connected iOS or Android device via device.py. The script installs the
build first unless you pass --installed.

When a cell's rounds disagree by more than --spread-limit, the script marks it as `best~[other]`
so bimodal arms stay visible in pasted tables. Use --rounds-file to accumulate rounds across
separate invocations so regen.py can spread rounds across a full pass.

Examples:

    # Occupancy table with threads as columns
    bench/report.py --filter 'bm_scaling_local/.*weight:0' --cols threads

    # Three-way burst comparison as markdown with three interleaved rounds
    bench/report.py --filter 'burst' --cols burst --metrics drain_us,best_ns_per_op \\
        --rounds 3 --markdown

    # Single-thread cost table across all three libraries
    bench/report.py --filter 'bm_(add|remove_miss|wc_set|tbb_q_push)/' \\
        --cols priority,subtree,queues
"""

import argparse
import json
import math
import os
import platform
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import device
import machine
from sleep_guard import format_duration, how_it_was_detected, interval_t

# Match make.py's do_run_bench path, with .exe on Windows only.
DEFAULT_BINARY = os.path.join("build", "bin", "joblet_bench" + (".exe" if platform.system() == "Windows" else ""))

# Suffixes that UseManualTime adds to benchmark names; exclude them from parsed keys.
IGNORED_NAME_PARTS = ("manual_time", "real_time")

# Metrics where a higher value is better. All other non-descriptive metrics use the minimum so
# interference does not bias the result. For these metrics, the minimum is the interfered round.
HIGHER_IS_BETTER = ("items_per_second", "background_ops", "low_per_ms", "low_coverage_pct")

# Descriptive metrics report run behavior rather than speed, so no round is the best round.
# The table reports the lowest value and labels the header "lowest, no better end".
# affinity_pct and owner_cv belong here too because owner_cv is meaningless when affinity_pct is low.
DESCRIPTIVE = ("samples", "remote_frac", "resident_low_pct", "resident_normal_pct",
               "resident_high_pct", "resident_realtime_pct", "max_spilled", "spill_pct",
               "evicted_per_node",
               "topology_cv", "affinity_pct", "owner_cv", "pub_groups", "pub_per_group",
               "pub_batched_pct", "pub_max_group", "pub_atomics_cap4_pct", "pub_atomics_pct",
               "miss_pct", "stall_pct", "same_layer_pct", "next_layer_pct", "mean_layer_stride",
               "bound_live", "capacity_entries", "max_live", "max_live_per_thread",
               "mean_live_per_thread", "under_leaf_pct", "pop_samples", "boosted_per_ms",
               "ticks_per_ms", "sleeps_per_node", "wakes_per_node", "resident_current_pct",
               "resident_next_pct", "resident_render_pct", "render_share_pct", "masked_miss_pct")


def statistic_name(metric):
    if metric in HIGHER_IS_BETTER:
        return "max"
    if metric in DESCRIPTIVE:
        return "lowest, no better end"
    return "min"


def pick_best(metric, values):
    """Return (best, other) for a metric across rounds."""
    if metric in HIGHER_IS_BETTER:
        return max(values), min(values)
    return min(values), max(values)


def parse_name(name):
    """Split a benchmark name into its function label and key:value argument dict.

    Google Benchmark mixes ArgNames and explicit Name() tags into the same slash-delimited name.
    This parser treats both as keys so one --cols option works across joblet and comparison arms.
    """
    parts = [p for p in name.split("/") if p not in IGNORED_NAME_PARTS]
    function = parts[0]
    keys = {}
    for part in parts[1:]:
        key, sep, value = part.partition(":")
        if not sep:
            # A part without a colon identifies the arm rather than a swept argument.
            function += "/" + part
        elif key in keys:
            # Name() tags appear before ArgNames. When both use the same key (such as queues in
            # bm_tbb_q_scaling_aliased), move the earlier tag into the function label so two arms
            # do not overwrite each other.
            function += "/" + key + ":" + keys[key]
            keys[key] = value
        else:
            keys[key] = value
    return function, keys


def sort_key(value):
    """Sort numeric strings by value so threads:10 appears after threads:9."""
    try:
        return (0, float(value), "")
    except ValueError:
        return (1, 0.0, value)


# Column name for benchmarks that sweep none of the keys in a multi-key --cols list.
NO_SWEEP_COLUMN = "(no sweep)"


def pick_column(keys, cols_keys):
    """Select the first --cols key present in keys, remove it, and return (key, value).

    Order in --cols matters when an arm carries both an identity key and a swept key. Put the swept
    key first. That lets one table combine joblet, Work Contracts, and oneTBB rows that sweep
    different arguments.
    """
    for key in cols_keys:
        if key in keys:
            return key, keys.pop(key)
    return None, None


def run_once_on_device(target, bench_filter, extra, index, rounds):
    """Run one round on a device, refuse if the device slept, and return (benchmarks, context)."""
    arguments = []
    if bench_filter:
        arguments.append("--benchmark_filter=" + bench_filter)
    arguments.extend(extra)

    document, guard = target.run(arguments)
    if device.suspended(guard):
        raise SystemExit("\n".join(["", "REFUSED: the device stopped running during round "
                                    f"{index + 1} of {rounds}.", ""]
                                   + device.suspension_lines(guard, "bench/report.py")))

    # Match the host empty-stdout error so filter mistakes give the same guidance.
    if document is None:
        raise SystemExit(
            f"{target.bundle_id} wrote no report for filter {bench_filter!r}. Benchmark names end "
            f"in '/manual_time', so a filter anchored with $ will not match; try without the anchor.")
    return document["benchmarks"], document.get("context", {})


def run_once(binary, bench_filter, extra):
    argv = [binary, "--benchmark_format=json"]
    if bench_filter:
        argv.append("--benchmark_filter=" + bench_filter)
    argv.extend(extra)

    result = subprocess.run(argv, capture_output=True, text=True)
    if result.returncode != 0:
        sys.stderr.write(result.stderr)
        raise SystemExit(f"{binary} exited {result.returncode}")

    # Google Benchmark prints its banner to stderr and JSON to stdout.
    # If stdout is empty, guide the user away from $ anchors because names end in /manual_time.
    if not result.stdout.strip():
        sys.stderr.write(result.stderr)
        raise SystemExit(
            f"{binary} produced no JSON for filter {bench_filter!r}. Benchmark names end in "
            f"'/manual_time', so a filter anchored with $ will not match; try without the anchor.")

    # The JSON context carries the binary ISA level and arm64 flags for the table header.
    try:
        document = json.loads(result.stdout)
        return document["benchmarks"], document.get("context", {})
    except (json.JSONDecodeError, KeyError) as error:
        sys.stderr.write(result.stdout[:2000])
        raise SystemExit(f"could not read JSON from {binary}: {error}")


def sleep_refusal(interval, index, rounds, inside_a_round):
    """Format the refusal message when the host slept during or between rounds.

    Distinguish the two cases: sleep inside a round voids that round's numbers, while sleep
    between rounds leaves prior rounds intact but shows the host will likely sleep again.
    """
    lines = ["", "REFUSED: the machine slept while this table was being measured."]

    if inside_a_round:
        lines += [
            "",
            f"  {format_duration(interval.slept)} of sleep landed inside round {index + 1} of "
            f"{rounds}, which ran for {format_duration(interval.monotonic)} of CPU time across "
            f"{format_duration(interval.wall)} of wall clock.",
            "",
            "  That round is discarded rather than folded in, and with it the table: a window that",
            "  spans a sleep records almost no work against enormous wall time, and --rounds hides",
            "  that instead of showing it. The best-of picks one of the surviving rounds and all",
            "  that is left of the sleep is a spread flag, which reads as a noisy workload. At",
            "  --rounds 1 nothing survives it and the collapsed number is the cell.",
        ]
    else:
        lines += [
            "",
            f"  {format_duration(interval.slept)} of sleep landed between rounds, after "
            f"{index} of {rounds} completed.",
            "",
            "  Nothing measured so far is wrong -- no benchmark was running -- but a machine that",
            "  suspends between rounds will suspend during one, and an interleaved table is only",
            "  comparable if every round of it ran under the same conditions.",
        ]

    lines += how_it_was_detected("bench/report.py")
    return "\n".join(lines)


def collect(target, bench_filter, extra, rounds, metrics):
    """Run the filter for `rounds` separate invocations and gather each requested metric.

    Separate invocations interleave arms in registration order (A/B/A/B). With
    --benchmark_repetitions, the binary runs AAA/BBB and allows thermal drift between arms.
    """
    samples = {}
    errors = []
    context = {}
    rounds = max(1, rounds)

    gap = interval_t()
    for index in range(rounds):
        # Check the gap before the round starts so a prior sleep stops the run immediately.
        if gap.close().hit_by_sleep():
            raise SystemExit(sleep_refusal(gap, index, rounds, inside_a_round=False))

        round_interval = interval_t()
        if not isinstance(target, str):
            entries, context = run_once_on_device(target, bench_filter, extra, index, rounds)
        else:
            entries, context = run_once(target, bench_filter, extra)
        round_interval.close()

        # Check for sleep before merge so a collapsed round never enters the table or hides under
        # best-of selection as a spread mark.
        if round_interval.hit_by_sleep():
            raise SystemExit(sleep_refusal(round_interval, index, rounds, inside_a_round=True))

        for entry in entries:
            if entry.get("error_occurred"):
                errors.append((entry["name"], entry.get("error_message", "")))
                continue

            function, keys = parse_name(entry["name"])
            point = (function, tuple(sorted(keys.items())))

            for metric in metrics:
                if metric in entry:
                    samples.setdefault(point, {}).setdefault(metric, []).append(float(entry[metric]))

        gap = interval_t()

    return samples, errors, context


# A rounds file stores prior rounds for one table so regen.py can spread rounds across a pass.
def load_rounds(path):
    """Load saved samples, errors, context, and round count, or return empty defaults."""
    if not path or not os.path.exists(path):
        return {}, [], {}, 0

    with open(path) as handle:
        saved = json.load(handle)

    samples = {}
    for point in saved["samples"]:
        key = (point["function"], tuple(tuple(pair) for pair in point["keys"]))
        samples[key] = {metric: list(values) for metric, values in point["metrics"].items()}
    return samples, [tuple(error) for error in saved["errors"]], saved["context"], saved["rounds"]


def save_rounds(path, samples, errors, context, rounds):
    points = [{"function": function, "keys": [list(pair) for pair in keys], "metrics": metrics}
              for (function, keys), metrics in samples.items()]
    with open(path, "w") as handle:
        json.dump({"rounds": rounds, "samples": points, "errors": errors, "context": context}, handle)


def merge_samples(into, more):
    for point, by_metric in more.items():
        for metric, values in by_metric.items():
            into.setdefault(point, {}).setdefault(metric, []).extend(values)


def format_value(value):
    if value == 0:
        return "0"
    magnitude = abs(value)
    if magnitude >= 1000:
        return f"{value:.0f}"
    if magnitude >= 100:
        return f"{value:.1f}"
    if magnitude >= 1:
        return f"{value:.2f}"
    return f"{value:.4f}"


def build_table(samples, cols_keys, metrics, spread_limit):
    """Arrange samples into rows and columns with the best round for each metric."""
    rows = {}
    col_values = set()
    loose = []
    dropped = set()

    for (function, key_tuple), by_metric in samples.items():
        keys = dict(key_tuple)
        col_key, col = pick_column(keys, cols_keys)
        if col is None:
            if len(cols_keys) == 1:
                # Drop benchmarks that do not sweep the single pivot key, and record them so a
                # misspelled --cols value is not silent.
                dropped.add(function)
                continue

            # With multiple --cols keys, keep unswept benchmarks in a shared column so rows like
            # bm_remove_miss sit beside bm_add.
            col_key, col = None, NO_SWEEP_COLUMN

        col_values.add((col_key, col))
        label_parts = [function] + [f"{k}:{keys[k]}" for k in sorted(keys)]
        label = " ".join(label_parts)

        cells = []
        for metric in metrics:
            values = by_metric.get(metric)
            if not values:
                cells.append("-")
                continue
            best, other = pick_best(metric, values)
            text = format_value(best)

            # Best-of hides bimodal arms whose cost shifts with contention. Mark any metric whose
            # rounds exceed spread_limit as `best~[other]` so both ends stay visible in pasted
            # tables. A zero minimum with a non-zero maximum has infinite relative spread because
            # counters like max_spilled can stay zero in one round and overflow in another.
            low, high = min(values), max(values)
            if len(values) > 1 and low != high:
                spread = math.inf if low == 0 else (high - low) / low
                if spread > spread_limit:
                    text += f"~[{format_value(other)}]"
                    loose.append((label, col_key or "cols", col, metric, spread, best, other))

            cells.append(text)

        rows.setdefault(label, {})[(col_key, col)] = " / ".join(cells)

    # Group columns by --cols key order, then sort numerically within each group.
    # Place the no-sweep column last.
    def column_order(column):
        key, value = column
        position = cols_keys.index(key) if key in cols_keys else len(cols_keys)
        return (position, sort_key(value))

    ordered_cols = sorted(col_values, key=column_order)
    return rows, ordered_cols, loose, sorted(dropped)


def row_sort_key(label):
    """Group rows by numeric key:value pairs so threads:1 blocks precede threads:8."""
    parts = label.split()
    key = []
    for part in parts[1:]:
        k, sep, v = part.partition(":")
        if sep:
            key.append((k, sort_key(v)))
    return (sorted(key), parts[0])


def render(rows, cols, metrics, markdown):
    header = [""] + [c if key is None else f"{key} {c}" for key, c in cols]
    body = [[label] + [rows[label].get(c, "-") for c in cols] for label in sorted(rows, key=row_sort_key)]

    if markdown:
        lines = ["| " + " | ".join(header) + " |",
                 "|" + "|".join("---" for _ in header) + "|"]
        lines.extend("| " + " | ".join(r) + " |" for r in body)
        return "\n".join(lines)

    widths = [max(len(row[i]) for row in [header] + body) for i in range(len(header))]
    lines = ["  ".join(cell.ljust(widths[i]) for i, cell in enumerate(header))]
    lines.extend("  ".join(cell.ljust(widths[i]) for i, cell in enumerate(row)) for row in body)
    return "\n".join(lines)


def main():
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--filter", default="", help="passed through as --benchmark_filter")
    parser.add_argument("--cols", required=True,
                        help="the swept argument to use as columns, e.g. threads or burst. Several "
                             "may be given comma separated, and each benchmark is pivoted on the "
                             "first one it carries, which is how joblet, Work Contracts and oneTBB "
                             "land in one table despite sweeping different arguments")
    parser.add_argument("--metrics", default="best_ns_per_op",
                        help="comma separated counters to show in each cell, in order")
    parser.add_argument("--rounds", type=int, default=1,
                        help="run the whole filter this many times, interleaving the arms, and take "
                             "the best round of each cell -- the minimum for a time, the maximum for "
                             "a throughput. Three is what the methodology section asks "
                             "for when a difference under a few percent has to be trusted")
    parser.add_argument("--spread-limit", type=float, default=0.05,
                        help="flag any cell whose rounds disagree by more than this fraction")
    parser.add_argument("--rounds-file",
                        help="add this run's rounds to the rounds this file already holds and save "
                             "them back, then print the table over all of them. With --rounds 0 it "
                             "measures nothing and only prints. regen.py uses it to spread the rounds "
                             "of a table over a whole pass")
    parser.add_argument("--no-table", action="store_true",
                        help="measure and save to --rounds-file, and print no table")
    parser.add_argument("--markdown", action="store_true", help="emit a markdown table")
    parser.add_argument("--binary", default=DEFAULT_BINARY)
    parser.add_argument("--device", nargs="?", const="",
                        help="run on a connected iOS device through the app in bench/main_ios/, or on "
                             "an Android device through adb, named by name, UDID, adb serial or "
                             "model. Without a value, the one connected device")
    parser.add_argument("--app",
                        help="the build that --device installs: the iOS app that make.py -compiler "
                             "ios builds, or the executable that make.py -compiler android builds. "
                             "Defaults to the one make.py builds for the device's platform")
    parser.add_argument("--installed", action="store_true",
                        help="with --device, run the app the device already holds and install nothing")
    parser.add_argument("rest", nargs="*", help="extra arguments passed to the benchmark binary")
    args = parser.parse_args()

    metrics = [m.strip() for m in args.metrics.split(",") if m.strip()]
    cols_keys = [c.strip() for c in args.cols.split(",") if c.strip()]
    if not cols_keys:
        raise SystemExit("--cols needs at least one argument name")

    if args.rounds < 0:
        raise SystemExit("--rounds cannot be negative")
    if (args.rounds == 0 or args.no_table) and not args.rounds_file:
        raise SystemExit("--rounds 0 and --no-table need --rounds-file, or nothing is measured or kept")

    # Connect to the device even when --rounds is 0 because the table header prints its identity.
    target = args.binary
    if args.device is not None:
        target = device.connect(args.device, args.app)
        if args.rounds > 0 and not args.installed:
            target.install()
    elif not os.path.exists(args.binary):
        raise SystemExit(f"{args.binary} not found, build it with ./bench.sh or make.py -build -bench")

    samples, errors, context, rounds = load_rounds(args.rounds_file)
    if args.rounds > 0:
        measured, new_errors, new_context = collect(target, args.filter, args.rest, args.rounds,
                                                    metrics)
        merge_samples(samples, measured)
        errors += new_errors
        context = new_context or context
        rounds += args.rounds
        if args.rounds_file:
            save_rounds(args.rounds_file, samples, errors, context, rounds)

    if args.no_table:
        return

    # Report each benchmark error once rather than once per round.
    for name, message in dict.fromkeys(errors):
        sys.stderr.write(f"skipped with error: {name}: {message}\n")

    if not samples:
        raise SystemExit("no benchmarks matched the filter")

    rows, cols, loose, dropped = build_table(samples, cols_keys, metrics, args.spread_limit)
    if dropped:
        sys.stderr.write(
            f"not shown, these do not sweep {args.cols!r}: {', '.join(dropped)}\n")

    if not rows:
        raise SystemExit(f"nothing matched the filter sweeps {args.cols!r}")

    # Print the statistic per metric because throughput metrics use max while times use min.
    statistic = ", ".join(f"{m}: {statistic_name(m)}" for m in metrics)
    # Print machine identity and binary ISA level above the table so misplaced pastes are visible.
    stamp = target.stamp(context) if not isinstance(target, str) else machine.stamp()
    # Include arm64 target and walk mode when present because ISA level alone does not specify them.
    arm = ""
    if context.get('joblet_arm_target', 'n/a') != 'n/a':
        arm = f"   arm: {context['joblet_arm_target']}   relaxed walk: {context.get('joblet_relaxed_walk', 'unknown')}"
    print(f"machine: {stamp}   isa: {context.get('joblet_isa', 'unknown')}{arm}")
    print(f"metrics: {' / '.join(metrics)}   rounds: {rounds}   "
          f"(best round of each cell -- {statistic})")
    if loose:
        print(f"~ marks a cell whose rounds disagreed by more than "
              f"{args.spread_limit * 100:.0f}%, and the bracket after it holds the other end; read "
              f"it as a range, not a number")
    print()
    print(render(rows, cols, metrics, args.markdown))

    # Write spread warnings to stderr so redirected tables still surface unstable cells.
    for label, col_key, col, metric, spread, best, other in sorted(loose, key=lambda x: -x[4]):
        movement = "off zero" if math.isinf(spread) else f"{spread * 100:.1f}%"
        sys.stderr.write(
            f"loose: {label} {col_key}:{col} {metric} moved {movement} "
            f"across rounds (reported {format_value(best)}, other end {format_value(other)})\n")


if __name__ == "__main__":
    main()
