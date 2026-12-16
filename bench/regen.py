#!/usr/bin/env python3

# Copyright Nicholas Frechette

"""Run the benchmark commands recorded in the platform and question documents.

A full run of the suite takes too long and no table needs every registered benchmark. This script
parses the recorded bench/report.py and ./build/bin/wc_ref commands directly from the markdown
documents so the script cannot drift from the tables.

docs/benchmark.md is the contract and holds no tables. Each docs/benchmark_*.md file describes one
machine and declares `<!-- machine-match: ... -->` and `<!-- isa-match: ... -->` markers. Question
documents under docs/benchmarks/ group tables by topic, with each machine subsection tagged by
`<!-- machine: ... -->`. The script resolves the host's platform document, verifies the binary ISA
level, and runs only that machine's commands in the order listed in docs/benchmark.md.

The script does not merge filters into one pass because each table interleaves its own set of arms.
By default, it spreads rounds across the pass via report.py's --rounds-file. It runs round 1 of
every table, then round 2, so each cell spans the full session. Use --back-to-back to run all
rounds of each table together. If the platform document declares a `<!-- sentinel: ... -->`
command, the script runs it before each round and after the last round to record machine state.

If the host sleeps during or between commands, the script stops immediately and refuses the pass
(see sleep_guard.py). Inhibit sleep before a pass: `caffeinate -dimsu` on macOS or
`systemd-inhibit --what=idle:sleep` on Linux.

Use --device to measure a connected iOS or Android device via device.py. The device replaces the
host for machine-match and ISA checks, installs the build once at start, and skips host-only
wc_ref commands.

Examples:

    bench/regen.py --list                  # List this host's sections and commands without a run
    bench/regen.py                         # Run every table in contract index order
    bench/regen.py --section 'priorit'     # Run only sections whose title matches
    bench/regen.py --rounds 1 --section .  # Fast smoke pass (not quotable numbers)
    bench/regen.py --markdown > tables.md  # Emit markdown tables ready to paste

    bench/regen.py --document docs/benchmark_zen_plus.md --list   # List another machine's tables
    bench/regen.py --document docs/benchmarks/priorities.md       # Run this host's subsections
"""

import argparse
import glob
import json
import os
import platform
import re
import shlex
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import device
import machine
from sleep_guard import (SLEEP_SKEW_LIMIT_SECONDS, format_duration, how_it_was_detected, interval_t)

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# Contract document that holds no tables; reject it with a dedicated error message.
CORE_DOCUMENT = os.path.join("docs", "benchmark.md")
PLATFORM_DOCUMENTS = os.path.join("docs", "benchmark_*.md")
# Question documents, each with one subsection per machine.
QUESTION_DOCUMENT_DIRECTORY = os.path.join("docs", "benchmarks")
QUESTION_DOCUMENTS = os.path.join(QUESTION_DOCUMENT_DIRECTORY, "*.md")
# Whole-line marker under a machine subsection header that names its platform document under docs/.
MACHINE_SCOPE = re.compile(r"^<!--\s*machine:\s*(\S+?)\s*-->$")
# Match make.py's do_run_bench path, with .exe on Windows only.
BINARY = os.path.join("build", "bin", "joblet_bench" + (".exe" if platform.system() == "Windows" else ""))

# Build command printed when a required comparison arm is absent from the binary.
BUILD_WITH_ARMS = "python3 make.py -build -bench -compare_wc -compare_tbb -config release"

# Commands that produce table rows; ignore other fenced shell examples such as sysctl.
TABLE_SOURCES = ("bench/report.py", "./build/bin/wc_ref")


class command_t:
    """Represent one runnable table command with its section title and source location.

    `machine` holds the platform document path from a question document subsection, or None for a
    command inside a platform document itself.
    """

    def __init__(self, section, document, line_number, argv, notes, machine=None):
        self.section = section
        self.document = document
        self.line_number = line_number
        self.argv = argv
        self.notes = notes
        self.machine = machine

    def where(self):
        return f"{self.document}:{self.line_number}"

    def label(self):
        """Return the section title, plus the machine file name when multiple machines appear."""
        if self.machine is None:
            return self.section
        return f"{self.section}  [{os.path.basename(self.machine)}]"

    def text(self):
        return shlex.join(self.argv)

    def needs(self):
        """Return the comparison arms (`wc`, `tbb`) that this command's filter requires.

        Check arms before any run because rebuilds drop comparison flags by default. An absent arm
        would silently produce a narrower table instead of an error.
        """
        text = self.text()
        arms = set()
        if "wc_" in text:
            arms.add("wc")
        if "tbb_" in text:
            arms.add("tbb")
        return arms


def is_question_document(path):
    return os.path.dirname(os.path.abspath(path)) == os.path.abspath(QUESTION_DOCUMENT_DIRECTORY)


def parse_document(path):
    """Extract all table source commands from fenced code blocks with their section titles.

    In a question document, use the parent section title above the machine subsection so --section
    selects a question across all machines. A machine scope ends at the next header of equal or
    higher level.
    """
    question_document = is_question_document(path)
    commands = []
    section = "(preamble)"
    headings = []            # (level, title) stack of parent headers, outermost first
    scope = None             # platform document named by the active machine subsection
    scope_level = None
    in_block = False
    pending = []     # command lines joined with backslash continuation
    notes = []       # comment lines that precede the command
    start_line = 0

    with open(path, "r") as document:
        for line_number, line in enumerate(document, 1):
            line = line.rstrip("\n")

            if line.startswith("```"):
                in_block = not in_block
                pending, notes = [], []
                continue

            if not in_block:
                heading = re.match(r"^(#+)\s+(.*)$", line)
                if heading:
                    level = len(heading.group(1))
                    while headings and headings[-1][0] >= level:
                        headings.pop()
                    headings.append((level, heading.group(2).strip()))
                    section = headings[-1][1]
                    if scope_level is not None and level <= scope_level:
                        scope, scope_level = None, None
                    continue

                marker = MACHINE_SCOPE.match(line.strip())
                if marker and question_document and headings:
                    scope = os.path.normpath(os.path.join("docs", marker.group(1)))
                    if not os.path.exists(scope):
                        raise SystemExit(f"{path}:{line_number} names {scope}, which does not exist")
                    scope_level = headings[-1][0]
                    parents = [title for level, title in headings if level < scope_level]
                    section = parents[-1] if parents else "(preamble)"
                continue

            stripped = line.strip()
            if not stripped:
                continue

            if stripped.startswith("#"):
                notes.append(stripped.lstrip("#").strip())
                continue

            if not pending:
                if not stripped.startswith(TABLE_SOURCES):
                    notes = []
                    continue
                start_line = line_number

            continued = stripped.endswith("\\")
            pending.append(stripped[:-1] if continued else stripped)
            if continued:
                continue

            # Remove inline comments before split. Require whitespace before # so regexes may use #.
            parts = re.split(r"\s#", " ".join(pending), maxsplit=1)
            code = parts[0]
            if len(parts) > 1 and parts[1].strip():
                notes.append(parts[1].strip())

            if question_document and scope is None:
                raise SystemExit(
                    f"{path}:{start_line} holds a table source outside a machine subsection.\n"
                    f"Put it under a heading with a <!-- machine: benchmark_<machine>.md --> marker, "
                    f"so that only that machine measures it.")

            commands.append(command_t(section, path, start_line, shlex.split(code), notes, scope))
            pending, notes = [], []

    return commands


def question_documents():
    """Return question document paths in the order listed in docs/benchmark.md.

    Refuse unlisted files under docs/benchmarks/ so a new question document cannot be skipped
    silently during a full pass.
    """
    listed = []
    with open(CORE_DOCUMENT) as core:
        for name in re.findall(r"\]\(benchmarks/([\w.-]+\.md)\)", core.read()):
            path = os.path.join(QUESTION_DOCUMENT_DIRECTORY, name)
            if path not in listed:
                listed.append(path)

    present = sorted(glob.glob(QUESTION_DOCUMENTS))
    unlisted = [d for d in present if d not in listed]
    if unlisted:
        raise SystemExit(f"{', '.join(unlisted)} not linked from {CORE_DOCUMENT}'s index of question "
                         f"documents. Add it there; that list is the order of a pass.")
    missing = [d for d in listed if d not in present]
    if missing:
        raise SystemExit(f"{CORE_DOCUMENT} links {', '.join(missing)}, which does not exist")
    return listed


def question_commands(platform_document):
    """Return all commands from question document subsections that name platform_document."""
    wanted = os.path.normpath(platform_document)
    commands = []
    for document in question_documents():
        commands += [c for c in parse_document(document) if c.machine == wanted]
    return commands


def resolve_document(explicit, brand=None, stamp=None):
    """Resolve the platform document path and return (path, is_this_host).

    is_this_host gates actual measurement. --list and --dry-run do not require a host match so
    callers can inspect another machine's document from any host.

    Device runs pass the device identity and summary in place of the host.
    """
    brand = machine.cpu_brand() if brand is None else brand
    stamp = machine.stamp() if stamp is None else stamp
    documents = sorted(glob.glob(PLATFORM_DOCUMENTS))

    if explicit:
        if os.path.abspath(explicit) == os.path.abspath(CORE_DOCUMENT):
            raise SystemExit(
                f"{CORE_DOCUMENT} is the contract and holds no tables by design.\n"
                f"The numbers live in the platform documents: {', '.join(documents) or 'none found'}")
        return explicit, machine.matches_host(machine.document_marker(explicit), brand)

    matched = [d for d in documents if machine.matches_host(machine.document_marker(d), brand)]

    if len(matched) == 1:
        return matched[0], True

    lines = [f"this host is {stamp}"]
    if len(matched) > 1:
        lines.append("and more than one document claims it: " + ", ".join(matched))
    else:
        lines.append("and no platform document claims it. What each one declares:")
        for document in documents:
            marker = machine.document_marker(document)
            if marker is None:
                state = "no machine-match marker"
            elif machine.UNSET in marker:
                state = "marker not filled in yet"
            else:
                state = f"machine-match: {marker}"
            lines.append(f"  {document}  ({state})")
    lines.append("")
    lines.append("Fix the machine-match marker in the document for this machine, or name one "
                 "explicitly with --document. A document may be listed from any host; only running "
                 "one needs the host to match it.")
    raise SystemExit("\n".join(lines))


def list_benchmarks(binary):
    """Return every benchmark name registered by the binary in registration order."""
    result = subprocess.run([binary, "--benchmark_list_tests"], capture_output=True, text=True)
    if result.returncode != 0:
        sys.stderr.write(result.stderr)
        raise SystemExit(f"{binary} could not list its benchmarks")

    return result.stdout.split()


def registered_arms(names):
    """Return the set of comparison arms (`wc`, `tbb`) registered in the binary."""
    arms = set()
    if any(name.startswith("bm_wc") for name in names):
        arms.add("wc")
    if any(name.startswith("bm_tbb") for name in names):
        arms.add("tbb")
    return arms


def binary_isa_level(binary, sample_name):
    """Query the binary ISA level from its Google Benchmark JSON context.

    A filter with no matches prints no JSON, so run the first listed benchmark for one iteration.
    """
    result = subprocess.run([binary, "--benchmark_format=json", "--benchmark_min_time=1x",
                             "--benchmark_filter=" + re.escape(sample_name)],
                            capture_output=True, text=True)
    if result.returncode != 0 or not result.stdout.strip():
        sys.stderr.write(result.stderr)
        raise SystemExit(f"{binary} could not report its context")

    try:
        return json.loads(result.stdout).get("context", {}).get("joblet_isa")
    except json.JSONDecodeError:
        return None


def isa_refusal(document, declared, built, binary):
    """Format the refusal message when the document ISA marker disagrees with the binary ISA."""
    return "\n".join([
        "",
        f"REFUSED: {document} declares isa-match {declared!r}, and {binary} holds {built!r}.",
        "",
        "  Every table in a document is measured at one level. The level decides whether a mask",
        "  operation is one instruction or twelve, so mixing two of them gives a document whose",
        "  cells cannot be read against each other, and no cell shows which level made it.",
        "",
        f"  Build the level the document declares:  python3 make.py -build -bench -isa {declared}",
        "  Or change the marker, and re-measure every table under it.",
        "",
    ])


# Whole-line marker in a platform document that names its sentinel report.py command.
SENTINEL = re.compile(r"^<!--\s*sentinel:\s*(bench/report\.py\s.+?)\s*-->$")


def read_sentinel(document):
    """Return the argv list for the platform document's sentinel command, or None."""
    with open(document) as handle:
        for line in handle:
            found = SENTINEL.match(line.strip())
            if found:
                return shlex.split(found.group(1))
    return None


def command_rounds(argv):
    """Return the round count requested by a report.py command, where the last --rounds wins."""
    rounds = 1
    for index, arg in enumerate(argv):
        if arg == "--rounds" and index + 1 < len(argv):
            rounds = int(argv[index + 1])
        elif arg.startswith("--rounds="):
            rounds = int(arg.split("=", 1)[1])
    return max(1, rounds)


def apply_overrides(argv, rounds, markdown, target=None):
    """Append CLI overrides so report.py's parser lets the last flag win."""
    if not argv[0].endswith("report.py"):
        # wc_ref does not accept report.py flags.
        return argv

    argv = list(argv)
    if target is not None:
        argv = with_device(argv, target)
    if rounds is not None:
        argv.extend(["--rounds", str(rounds)])
    if markdown and "--markdown" not in argv:
        argv.append("--markdown")
    return argv


def with_device(argv, target):
    """Insert device flags into a report.py command after the script path.

    Place them before positional extra arguments so report.py parses them instead of pass-through.
    """
    options = ["--device", target.udid, "--app", target.app, "--installed"]
    return argv[:1] + options + argv[1:]


def device_isa_level(target, sample_name):
    """Query the ISA level from a device target by one iteration of sample_name."""
    document, _ = target.run(["--benchmark_min_time=1x", "--benchmark_filter=" + re.escape(sample_name)])
    if document is None:
        raise SystemExit(f"{target.bundle_id} could not report its context")
    return document.get("context", {}).get("joblet_isa")


def run(argv):
    """Run one command with the current Python interpreter for .py scripts and return (code, interval)."""
    if argv[0].endswith(".py"):
        argv = [sys.executable] + argv

    interval = interval_t()
    result = subprocess.call(argv)
    return result, interval.close()


def sleep_refusal(slept_during, slept_between, completed, runnable):
    """Format the refusal message when the host slept during or between commands.

    Distinguish the two cases: sleep inside a command voids that command's tables, while sleep
    between commands leaves prior tables intact but indicates the host will likely sleep again.
    """
    lines = ["", "REFUSED: the machine slept during this pass, so its numbers are not measurements."]

    if slept_during:
        command, interval = slept_during
        lines += [
            "",
            f"  {format_duration(interval.slept)} of sleep landed inside command {completed} of "
            f"{runnable}, {command.section if command else 'the sentinel'!r}.",
            f"  That command ran for {format_duration(interval.monotonic)} of CPU time across "
            f"{format_duration(interval.wall)} of wall clock.",
            "",
            "  Every table it printed is void. A timed window that spans a sleep records almost no",
            "  work against enormous wall time, which lands in the cell as an ordinary spread flag",
            "  rather than as an error -- there is no way to tell the good cells from the bad ones",
            "  afterwards, so the whole command's output goes.",
        ]
    else:
        lines += [
            "",
            f"  {format_duration(slept_between)} of sleep landed between commands, after "
            f"{completed} of {runnable} completed.",
            "",
            "  Those tables are intact -- nothing timed was running -- but this machine is going to",
            "  sleep under a pass that takes an hour, so the rest of it would not be.",
        ]

    lines += how_it_was_detected("bench/regen.py")
    return "\n".join(lines)


def main():
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--section", default="",
                        help="only run commands whose heading matches this regex, case insensitive")
    parser.add_argument("--list", action="store_true", help="print what would run and stop")
    parser.add_argument("--dry-run", action="store_true", help="the same, with the full command lines")
    parser.add_argument("--rounds", type=int,
                        help="override every report.py --rounds. Lower than the document asks for is "
                             "a smoke test and not a number to quote")
    parser.add_argument("--markdown", action="store_true",
                        help="add --markdown to every report.py, ready to paste back")
    parser.add_argument("--document",
                        help="which platform document to work on, or a question document in "
                             "docs/benchmarks/. Defaults to the platform document whose "
                             "machine-match marker names this host")
    parser.add_argument("--binary", default=BINARY)
    parser.add_argument("--device", nargs="?", const="",
                        help="measure a connected iOS device through the app in bench/main_ios/, or "
                             "an Android device through adb, named by name, UDID, adb serial or "
                             "model. Without a value, the one connected device")
    parser.add_argument("--app",
                        help="the build that --device installs: the iOS app that make.py -compiler "
                             "ios builds, or the executable that make.py -compiler android builds. "
                             "Defaults to the one make.py builds for the device's platform")
    parser.add_argument("--back-to-back", action="store_true",
                        help="run each table's rounds back to back, as one report.py call, rather "
                             "than spreading them over the pass")
    args = parser.parse_args()

    os.chdir(ROOT)

    # Resolve the device first so it replaces the host in all document and ISA checks.
    target = None
    brand, stamp = None, machine.stamp()
    if args.device is not None:
        target = device.connect(args.device, args.app)
        brand, stamp = target.identity(), target.stamp()

    # A question document contains all machines. List all of them, but run only this host's subsections.
    question_document = None
    if args.document and is_question_document(args.document):
        question_document = args.document
        if not os.path.exists(question_document):
            raise SystemExit(f"{question_document} not found")

    if question_document and (args.list or args.dry_run):
        document, is_this_host = question_document, True
    else:
        document, is_this_host = resolve_document(None if question_document else args.document,
                                                  brand, stamp)

    if not os.path.exists(document):
        raise SystemExit(f"{document} not found")

    if question_document is None:
        commands = parse_document(document) + question_commands(document)
    elif document == question_document:
        commands = parse_document(question_document)
    else:
        wanted = os.path.normpath(document)
        commands = [c for c in parse_document(question_document) if c.machine == wanted]

    if not commands:
        raise SystemExit(f"no table sources found for {document}"
                         f"{' in ' + question_document if question_document else ''}, "
                         f"has its format changed?")

    if args.section:
        pattern = re.compile(args.section, re.IGNORECASE)
        commands = [c for c in commands if pattern.search(c.section)]
        if not commands:
            raise SystemExit(f"no section matched {args.section!r}")

    if args.list or args.dry_run:
        print(f"{document}, {len(commands)} table sources"
              f"{'' if is_this_host else '  (NOT this host, listing only)'}")
        for command in commands:
            print(f"{command.label()}  ({command.where()})")
            if args.dry_run:
                # Quote arguments so a dry-run line can be pasted directly into a shell.
                print("    " + shlex.join(apply_overrides(command.argv, args.rounds, args.markdown,
                                                              target)))
        return

    # Require a host match before any measurement so numbers cannot land in the wrong document.
    if not is_this_host:
        raise SystemExit(
            f"{document} is not for this host ({stamp}).\n"
            f"Its machine-match marker is {machine.document_marker(document) or 'missing'}.\n"
            f"Run --list or --dry-run to read another machine's document; measuring into it needs "
            f"the marker to name this one.")

    if target is not None:
        # Install once for the whole pass so every table uses the same build.
        target.install()
        names = target.list_benchmarks()
        if not names:
            raise SystemExit(f"{target.bundle_id} registered no benchmarks")
    else:
        if not os.path.exists(args.binary):
            raise SystemExit(f"{args.binary} not found, build it with ./bench.sh or make.py -build -bench")

        names = list_benchmarks(args.binary)
        if not names:
            raise SystemExit(f"{args.binary} registered no benchmarks")

    # Verify the binary ISA level against the document's isa-match marker when declared.
    declared = machine.document_isa_marker(document)
    if target is not None:
        built = device_isa_level(target, names[0])
    else:
        built = binary_isa_level(args.binary, names[0])
    if declared is not None and machine.UNSET not in declared and declared != built:
        raise SystemExit(isa_refusal(document, declared, built,
                                     target.bundle_id if target is not None else args.binary))

    print(f"{document}  ({stamp}, isa {built or 'unknown'})")

    available = registered_arms(names)

    runnable, skipped, host_only = [], [], []
    for command in commands:
        missing = command.needs() - available
        if target is not None and not command.argv[0].endswith("report.py"):
            # Skip wc_ref in device passes because it runs on the host.
            host_only.append(command)
        elif missing:
            skipped.append((command, missing))
        else:
            runnable.append(command)

    # By default, spread rounds across the pass via --rounds-file and print all tables at the end.
    # This lets each cell span the whole pass instead of a two-minute window, while each round
    # still interleaves one table's arms. Run the optional sentinel before each round and after
    # the last round to record machine state.
    sentinel = read_sentinel(document)
    if sentinel and target is not None:
        sentinel = with_device(sentinel, target)
    if sentinel:
        missing = command_t("sentinel", document, 0, sentinel, []).needs() - available
        if missing:
            sys.stderr.write(f"no sentinel, it needs the {'/'.join(sorted(missing))} arm\n")
            sentinel = None
    steps = []          # (kind, command, argv, round_index, round_count)
    if args.back_to_back:
        for command in runnable:
            steps.append(("run", command, apply_overrides(command.argv, args.rounds, args.markdown, target), 1, 1))
    else:
        rounds_directory = tempfile.mkdtemp(prefix="regen_rounds_")
        rounds_files = {}
        wanted = {}
        for index, command in enumerate(runnable):
            argv = apply_overrides(command.argv, args.rounds, args.markdown, target)
            if argv[0].endswith("report.py"):
                rounds_files[index] = os.path.join(rounds_directory, f"{index}.json")
                wanted[index] = command_rounds(argv)

        most = max(wanted.values(), default=0)
        for round_index in range(1, most + 1):
            if sentinel:
                steps.append(("sentinel", None, sentinel + ["--rounds", "1"], round_index, most))
            for index, command in enumerate(runnable):
                if wanted.get(index, 0) >= round_index:
                    argv = apply_overrides(command.argv, args.rounds, args.markdown, target)
                    steps.append(("measure", command, argv + ["--rounds", "1", "--rounds-file",
                                  rounds_files[index], "--no-table"], round_index, most))
        if sentinel and most:
            steps.append(("sentinel", None, sentinel + ["--rounds", "1"], most + 1, most))

        for index, command in enumerate(runnable):
            argv = apply_overrides(command.argv, args.rounds, args.markdown, target)
            if index in rounds_files:
                argv = argv + ["--rounds", "0", "--rounds-file", rounds_files[index]]
            steps.append(("run", command, argv, 1, 1))

    failed = []
    total = 0.0
    completed = 0
    whole_run = interval_t()
    slept_during = None      # command interrupted by sleep; its numbers are void
    slept_between = 0.0      # sleep in untimed gaps; prior tables stay valid, but stop the pass
    gap = interval_t()
    table_index = 0
    for kind, command, argv, round_index, round_count in steps:
        # Check the gap before each step so a prior sleep stops the pass immediately.
        slept_between += gap.close().slept
        if slept_between > SLEEP_SKEW_LIMIT_SECONDS:
            break

        if kind == "sentinel":
            when = f"before round {round_index}" if round_index <= round_count else "after the last round"
            print(f"\n--- sentinel {when}  ({time.strftime('%H:%M:%S')})")
            print(f"    {shlex.join(argv)}\n")
        elif kind == "measure":
            print(f"--- round {round_index}/{round_count}  {command.label()}  ({command.where()})")
        else:
            table_index += 1
            print(f"\n=== [{table_index}/{len(runnable)}] {command.label()}  ({command.where()})")
            for note in command.notes:
                print(f"    note: {note}")
            # Show the document's command without the four temporary --rounds-file flags.
            shown = argv[:-4] if "--rounds-file" in argv else argv
            print(f"    {shlex.join(shown)}\n")
        sys.stdout.flush()

        result, interval = run(argv)
        total += interval.monotonic
        completed += 1
        if result != 0:
            failed.append((command, result))
            sys.stderr.write(f"failed: {command.section if command else 'sentinel'} exited {result}\n")

        # Check for sleep after every step so the pass stops at the first invalid result.
        if interval.hit_by_sleep():
            slept_during = (command, interval)
            break

        gap = interval_t()

    if slept_during or slept_between > SLEEP_SKEW_LIMIT_SECONDS:
        raise SystemExit(sleep_refusal(slept_during, slept_between, completed, len(steps)))

    # Print wall time alongside CPU time only when they differ by more than one second.
    elapsed = f"{format_duration(total)}"
    wall = whole_run.close().wall
    if abs(wall - total) > 1.0:
        elapsed += f" of CPU time across {format_duration(wall)} of wall clock"
    print(f"\n{len(runnable)} of {len(commands)} commands in {elapsed}")

    # Write skipped and failed commands to stderr so redirected tables still surface gaps.
    for command in host_only:
        sys.stderr.write(f"skipped, runs on the host and not on the device: {command.label()} "
                         f"({command.where()})\n")
    for command, missing in skipped:
        sys.stderr.write(
            f"skipped, needs the {'/'.join(sorted(missing))} arm: {command.label()} "
            f"({command.where()})\n")
    if skipped:
        sys.stderr.write(f"build the arms with: {BUILD_WITH_ARMS}\n")

    for command, result in failed:
        sys.stderr.write(f"failed with {result}: {command.text() if command else 'the sentinel'}\n")

    if skipped or failed:
        raise SystemExit(1)


if __name__ == "__main__":
    main()
