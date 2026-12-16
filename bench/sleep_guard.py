#!/usr/bin/env python3

# Copyright Nicholas Frechette

"""Detect machine sleep during a measurement.

A full pass over a platform document takes about an hour, so idle or maintenance sleep can occur
during a run. A timed window that spans sleep does not fail. Instead, it records almost no work
over a large wall time. The cell collapses and appears as an ordinary `~` spread mark, which looks
like a noisy workload rather than a suspended machine.

This module compares time.monotonic() against time.time() over the same interval. On supported
platforms, time.monotonic() stops during system sleep while time.time() continues to advance. The
difference between the two clocks gives the time the machine spent asleep.

Both report.py and regen.py share this module so their sleep checks do not drift apart. Each tool
writes its own refusal message because each tool knows its own step.
"""

import platform
import time

# Maximum seconds that the wall clock may run ahead of the monotonic clock before the guard treats
# the interval as a sleep. An NTP step is well under one second and clock drift is about a third of
# a second per hour, while system sleeps last minutes.
SLEEP_SKEW_LIMIT_SECONDS = 5.0


class interval_t:
    """Elapsed time on both the monotonic clock and the wall clock across one interval.

    The monotonic duration is the time to report. The gap against the wall clock shows whether the
    machine stopped execution during the interval.
    """

    def __init__(self):
        self.monotonic_start = time.monotonic()
        self.wall_start = time.time()
        self.monotonic = 0.0
        self.wall = 0.0

    def close(self):
        self.monotonic = time.monotonic() - self.monotonic_start
        self.wall = time.time() - self.wall_start
        return self

    @property
    def slept(self):
        """Return seconds that the wall clock ran ahead of the monotonic clock."""
        # Clamp at zero because a backward wall-clock jump is a clock adjustment, not negative sleep.
        return max(0.0, self.wall - self.monotonic)

    def hit_by_sleep(self):
        return self.slept > SLEEP_SKEW_LIMIT_SECONDS


def format_duration(seconds):
    if seconds < 60:
        return f"{seconds:.0f}s"
    return f"{int(seconds) // 60}m{int(seconds) % 60:02d}s"


def inhibit_sleep_command(tool):
    """Return the platform command that keeps the machine awake."""
    if platform.system() == "Darwin":
        return f"caffeinate -dimsu {tool} ..."
    if platform.system() == "Linux":
        return f"systemd-inhibit --what=idle:sleep {tool} ..."
    return f"prevent the machine from sleeping, then re-run {tool}"


def how_it_was_detected(tool):
    """Return the final lines that every refusal message prints for independent verification."""
    lines = [
        "",
        f"  Re-run with sleep inhibited:  {inhibit_sleep_command(tool)}",
        "",
        "  Detected by comparing the wall clock against a monotonic clock that does not tick while",
        "  the system is suspended.",
    ]
    if platform.system() == "Darwin":
        lines.append("  `pmset -g log | grep -i sleep` confirms it independently.")
    return lines
