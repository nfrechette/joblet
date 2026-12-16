#!/usr/bin/env python3
# Measure all benchmark tables on one machine and save every raw report for an archive.
#
# Usage, from the root of the tree:
#   python3 bench/machine_pass.py <output dir> [--document docs/benchmark_m1_max.md]
#       [--rounds N] [--section REGEX] [--limit N] [--sentinel] [--binary PATH]
#       [--device [UDID]] [--app PATH] [--archive PATH.tar.gz]
#
# Use this script for a machine that has no platform document yet. It borrows table commands from
# a reference platform document and runs them on the host or on a connected iOS or Android device.
# It uses the same round order as regen.py: round one of every table before round two of any table,
# then prints every table from its rounds file. Unlike regen.py, it saves the raw Google Benchmark
# JSON of every run and records machine evidence. See bench/machine_pass.md.

import argparse
import contextlib
import io
import json
import os
import platform
import re
import shlex
import shutil
import subprocess
import sys
import tarfile
import time

parser = argparse.ArgumentParser(description="Measure the benchmark tables on one machine, for an archive")
parser.add_argument("out", help="the output directory, which becomes the archive's top folder")
parser.add_argument("--root", default=".", help="the root of the tree")
parser.add_argument("--document", default=os.path.join("docs", "benchmark_m1_max.md"),
                    help="the platform document whose table commands to borrow")
parser.add_argument("--rounds", type=int, help="rounds a table, in place of each command's own")
parser.add_argument("--section", default="", help="only the questions whose heading matches")
parser.add_argument("--limit", type=int, default=0, help="only the first N tables")
parser.add_argument("--sentinel", action="store_true",
                    help="run the document's sentinel command before each round and after the last")
parser.add_argument("--binary", help="the host benchmark binary, report.py's default if not given")
parser.add_argument("--device", nargs="?", const="",
                    help="measure a connected iOS or Android device and not the host, by UDID, adb "
                         "serial, or the only one")
parser.add_argument("--app", help="the iOS app bundle or the Android executable, device.py's default if not given")
parser.add_argument("--archive", help="pack the output directory into this .tar.gz at the end")
args = parser.parse_args()

# Resolve caller-supplied paths before the script changes to the repository root.
out = os.path.abspath(args.out)
archive_path = os.path.abspath(args.archive) if args.archive else None
script_path = os.path.abspath(__file__)
os.chdir(args.root)
sys.path.insert(0, "bench")
import device
import machine
import regen
import report

raw_dir = os.path.join(out, "raw")
rounds_dir = os.path.join(out, "rounds")
tables_dir = os.path.join(out, "tables")
evidence_dir = os.path.join(out, "evidence")
for directory in (raw_dir, rounds_dir, tables_dir, evidence_dir):
    os.makedirs(directory, exist_ok=True)

log_file = open(os.path.join(out, "pass.log"), "a")


def log(text):
    line = f"[{time.strftime('%H:%M:%S')}] {text}"
    print(line, flush=True)
    log_file.write(line + "\n")
    log_file.flush()


def write(name, text):
    with open(os.path.join(evidence_dir, name), "w") as handle:
        handle.write(text)


def command_output(argv):
    try:
        result = subprocess.run(argv, capture_output=True, text=True)
        return result.stdout + result.stderr
    except OSError as error:
        return f"{argv[0]}: {error}\n"


# Wrap both host and device run paths so every raw JSON report saves under the active step label.
current = {"label": "unlabelled"}


def save_raw(arguments, guard, document):
    base = os.path.join(raw_dir, f"{current['label']}__{time.strftime('%Y%m%d-%H%M%S')}")
    with open(base + ".json", "w") as handle:
        json.dump({"arguments": arguments, "guard": guard, "report": document}, handle, indent=1)


def saving_run(original_run):
    def run(self, arguments, show_console=False):
        document, guard = original_run(self, arguments, show_console)
        save_raw(arguments, guard, document)
        return document, guard
    return run


# Wrap both the iOS and Android device run methods.
device.device_t.run = saving_run(device.device_t.run)
device.android_device_t.run = saving_run(device.android_device_t.run)

original_host_run = report.run_once


def saving_host_run(binary, bench_filter, extra):
    entries, context = original_host_run(binary, bench_filter, extra)
    # report.py owns the host sleep guard across the whole round, so pass None here.
    save_raw([binary, "--benchmark_filter=" + bench_filter] + list(extra), None,
             {"context": context, "benchmarks": entries})
    return entries, context


report.run_once = saving_host_run


def call_report(argv):
    """Run report.py in this process and return its exit code, stdout, and stderr."""
    stdout, stderr = io.StringIO(), io.StringIO()
    old_argv = sys.argv
    sys.argv = ["bench/report.py"] + argv
    code = 0
    try:
        with contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
            report.main()
    except SystemExit as error:
        code = error.code if isinstance(error.code, int) else 1
        if not isinstance(error.code, int) and error.code:
            stderr.write(str(error.code) + "\n")
    finally:
        sys.argv = old_argv
    return code, stdout.getvalue(), stderr.getvalue()


def slug(text):
    return re.sub(r"[^a-z0-9]+", "_", text.lower()).strip("_")[:50]


# Select the target and build the report.py options needed to reach it.
if args.device is not None:
    target = device.connect(args.device, args.app)
    target.install()
    target_options = ["--device", target.udid, "--app", target.app, "--installed"]
    names = target.list_benchmarks()
    identity = target.stamp()
    if isinstance(target, device.android_device_t):
        write("device_info.txt", target.info())
    else:
        write("device_info.txt", command_output(["xcrun", "devicectl", "device", "info", "details",
                                                 "--device", target.udid]))
else:
    binary = args.binary or report.DEFAULT_BINARY
    if not os.path.exists(binary):
        raise SystemExit(f"{binary} not found, build it with: "
                         "python3 make.py -build -bench -compare_wc -compare_tbb -config release")
    target_options = ["--binary", binary]
    names = regen.list_benchmarks(binary)
    identity = machine.stamp()
    system = platform.system()
    if system == "Darwin":
        details = command_output(["sysctl", "hw", "machdep.cpu"])
    elif system == "Linux":
        details = command_output(["lscpu"]) + command_output(["cat", "/proc/meminfo"])
    else:
        details = command_output(["systeminfo"])
    write("host_info.txt", f"{platform.uname()}\n\n{details}")

write("benchmark_list.txt", "\n".join(names) + "\n")
write("source_state.txt", command_output(["git", "log", "-1", "--format=commit %H%n%s"]) + "\n"
      + command_output(["git", "status", "--short"]))
write("uncommitted.patch", command_output(["git", "diff", "HEAD"]))
shutil.copy(script_path, out)

available = regen.registered_arms(names)
log(f"target: {identity}, arms: {', '.join(sorted(available)) or 'none'}, document: {args.document}")

commands = regen.parse_document(args.document) + regen.question_commands(args.document)
if args.section:
    pattern = re.compile(args.section, re.IGNORECASE)
    commands = [c for c in commands if pattern.search(c.section)]

# Skip commands that invoke another binary or need an arm absent from this build.
# This matches regen.py and prevents narrower tables with absent arms.
tables, skipped = [], []
for command in commands:
    if not command.argv[0].endswith("report.py"):
        skipped.append((command, "runs another binary"))
    elif command.needs() - available:
        skipped.append((command, f"needs the {'/'.join(sorted(command.needs() - available))} arm"))
    else:
        tables.append(command)
if args.limit:
    tables = tables[:args.limit]
for command, reason in skipped:
    log(f"skipped, {reason}: {command.label()} ({command.where()})")

steps = []
for index, command in enumerate(tables):
    argv = regen.apply_overrides(command.argv, args.rounds, True)[1:]
    label = f"{index:02d}_{slug(command.section)}"
    steps.append((command, argv, regen.command_rounds(argv), label, os.path.join(rounds_dir, label + ".json")))
log(f"{len(steps)} tables, {len(skipped)} skipped")

sentinel = regen.read_sentinel(args.document) if args.sentinel else None
failures = []
pass_start = time.time()

most = max((step[2] for step in steps), default=0)
for round_index in range(1, most + 2):
    if sentinel:
        current["label"] = f"sentinel_r{round_index}"
        code, stdout, stderr = call_report(target_options + sentinel[1:] + ["--rounds", "1"])
        with open(os.path.join(tables_dir, f"sentinel_r{round_index}.txt"), "w") as handle:
            handle.write(stdout + stderr)
        last = stdout.strip().splitlines()[-1] if stdout.strip() else stderr.strip()[-200:]
        log(f"sentinel {round_index}: exit {code} {last}")
    if round_index > most:
        break

    for command, argv, rounds, label, rounds_file in steps:
        if rounds < round_index:
            continue
        current["label"] = f"{label}__r{round_index}"
        started = time.time()
        code, stdout, stderr = call_report(target_options + argv + ["--rounds", "1", "--rounds-file",
                                                                    rounds_file, "--no-table"])
        log(f"round {round_index}/{rounds} {label}: exit {code} in {time.time() - started:.0f}s")
        if code != 0:
            failures.append((label, round_index, stderr.strip()[-500:]))
            log(f"    {stderr.strip()[-300:]}")
            # Stop the pass if a sleep refusal occurs because later results are not comparable.
            if "REFUSED" in stderr:
                log("refused, stopping the pass")
                raise SystemExit(1)

# Print every table from its rounds file in document order.
with open(os.path.join(out, "tables.md"), "w") as all_tables:
    for command, argv, rounds, label, rounds_file in steps:
        if not os.path.exists(rounds_file):
            text = "no rounds were measured\n"
        else:
            code, stdout, stderr = call_report(target_options + argv + ["--rounds", "0", "--rounds-file",
                                                                        rounds_file])
            text = stdout + ("\n" + stderr if stderr.strip() else "")
        with open(os.path.join(tables_dir, label + ".md"), "w") as handle:
            handle.write(text)
        all_tables.write(f"## {command.section}\n\n")
        all_tables.write(f"Source: `{command.where()}`\n\n")
        all_tables.write("```sh\n" + shlex.join(["bench/report.py"] + target_options[:2] + argv) + "\n```\n\n")
        all_tables.write(text + "\n")

log(f"pass done in {(time.time() - pass_start) / 60:.1f} minutes, {len(failures)} failed steps")
for label, round_index, error in failures:
    log(f"failed: {label} round {round_index}: {error[-200:]}")

if archive_path:
    with tarfile.open(archive_path, "w:gz") as archive:
        archive.add(out, arcname=os.path.basename(out))
    log(f"archive: {archive_path}")
