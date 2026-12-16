#!/usr/bin/env python3

# Copyright Nicholas Frechette

"""Run the benchmark suite on a connected iOS or Android device.

On iOS, the suite runs as an app bundle controlled through devicectl. On Android, adb pushes the
NDK executable to /data/local/tmp and runs it from a shell. Both classes share one interface, and
connect() selects the right one so report.py and regen.py do not branch on platform.

Both backends return the same Google Benchmark JSON document as a host run. On iOS, the app writes
its JSON to its Documents directory and this module copies it back, because devicectl mixes its own
lines into console output.

Each device target records its own sleep guard in a second JSON file. The host guard cannot observe
device sleep or iOS background suspension, which both void timed windows without an error.

The device identity replaces the host CPU brand string for machine-match checks. On iOS, identity()
uses the product name and product type, such as "iPad Pro (10.5-inch) (Model A1701) (iPad7,3)".
"""

import json
import os
import re
import shlex
import shutil
import subprocess
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# Default iOS app path produced by make.py -compiler ios -bench -build.
DEFAULT_APP = os.path.join(ROOT, "build", "ios", "bench", "main_ios", "Release-iphoneos", "joblet_bench.app")
DEFAULT_BUNDLE_ID = "com.joblet.bench"

# Default Android executable path from make.py -compiler android -bench -build, and its target folder.
# Every Android device lets the shell user write and execute files under /data/local/tmp.
DEFAULT_ANDROID_BINARY = os.path.join(ROOT, "build", "android", "bin", "joblet_bench")
ANDROID_DEVICE_DIRECTORY = "/data/local/tmp/joblet"

# Filter console output from --benchmark_list_tests to exclude devicectl status lines.
BENCHMARK_NAME = re.compile(r"^bm_\S+$")


def _devicectl(arguments, json_output=True, capture=True):
    """Run one devicectl command and return its exit code, parsed JSON result, and console text."""
    result_directory = tempfile.mkdtemp(prefix="joblet_devicectl_")
    try:
        command = ["xcrun", "devicectl"] + arguments
        result_path = os.path.join(result_directory, "result.json")
        if json_output:
            command += ["--json-output", result_path]

        process = subprocess.run(command, capture_output=capture, text=True)

        result = None
        if json_output and os.path.exists(result_path):
            with open(result_path) as handle:
                result = json.load(handle).get("result")

        console = (process.stdout or "") if capture else ""
        if process.returncode != 0 and capture:
            console += process.stderr or ""
        return process.returncode, result, console
    finally:
        shutil.rmtree(result_directory, ignore_errors=True)


class device_t:
    """Represent one connected iOS device and its installed benchmark app."""

    def __init__(self, selector, app=DEFAULT_APP, bundle_id=DEFAULT_BUNDLE_ID):
        self.app = app
        self.bundle_id = bundle_id
        self.udid, self.marketing_name, self.product_type = self._resolve(selector)
        self.name = self.udid

    @staticmethod
    def _resolve(selector):
        """Return the UDID, product name, and product type for the selected iOS device.

        An empty selector accepts only a single connected device. If multiple devices are attached,
        the caller must pick one so the run does not measure the wrong machine.
        """
        code, result, console = _devicectl(["list", "devices", "--quiet"])
        if code != 0 or result is None:
            raise SystemExit(f"devicectl could not list devices:\n{console}\n"
                             "It needs Xcode and not the Command Line Tools: set "
                             "DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer")

        # Check transportType instead of tunnel state because devicectl closes idle tunnels and
        # reopens them on the next command. make.py's find_ios_device uses the same check.
        connected = []
        for device in result.get("devices", []):
            hardware = device.get("hardwareProperties", {})
            connection = device.get("connectionProperties", {})
            if (hardware.get("platform") == "iOS" and hardware.get("reality") == "physical"
                    and connection.get("pairingState") == "paired" and "transportType" in connection):
                connected.append(device)

        if selector:
            wanted = [d for d in connected
                      if selector in (d["hardwareProperties"].get("udid"), d.get("identifier"),
                                      d.get("deviceProperties", {}).get("name"))]
        else:
            wanted = connected

        if len(wanted) != 1:
            names = ", ".join(f"{d.get('deviceProperties', {}).get('name')} "
                              f"({d['hardwareProperties'].get('udid')})" for d in connected)
            what = f"named {selector!r}" if selector else "connected"
            raise SystemExit(f"found {len(wanted)} iOS devices {what}, name one with --device. "
                             f"Connected: {names or 'none'}")

        hardware = wanted[0]["hardwareProperties"]
        return hardware["udid"], hardware.get("marketingName", ""), hardware.get("productType", "")

    def identity(self):
        """Return the string checked against a platform document's machine-match marker."""
        return f"{self.marketing_name} ({self.product_type})"

    def stamp(self, context=None):
        """Return a one-line device summary for table headers.

        The logical CPU count and cache line size come from the run JSON context, so a summary
        before the first run contains only the device identity.
        """
        parts = [self.identity()]
        if context:
            if context.get("num_cpus"):
                parts.append(f"{context['num_cpus']} logical")
            if context.get("joblet_cache_line"):
                parts.append(f"{context['joblet_cache_line']} byte line")
        return ", ".join(parts)

    def install(self):
        """Install the locally built app bundle onto the device."""
        if not os.path.isdir(self.app):
            raise SystemExit(f"{self.app} not found, build it with: "
                             "python3 make.py -compiler ios -bench -build -ios_team <team ID>")

        code, _, console = _devicectl(["device", "install", "app", "--quiet", "--device", self.udid,
                                       self.app])
        if code != 0:
            raise SystemExit(f"devicectl could not install {self.app}:\n{console}")

    def _launch(self, arguments, capture):
        """Launch the app with arguments and wait for it to exit."""
        code, _, console = _devicectl(["device", "process", "launch", "--device", self.udid,
                                       "--console", "--terminate-existing", self.bundle_id]
                                      + list(arguments), json_output=False, capture=capture)
        return code, console

    def _copy_back(self, source, destination):
        """Copy one file from the app Documents directory. Return False if the file is absent."""
        if os.path.exists(destination):
            os.remove(destination)

        code, _, _ = _devicectl(["device", "copy", "from", "--quiet", "--device", self.udid,
                                 "--domain-type", "appDataContainer",
                                 "--domain-identifier", self.bundle_id,
                                 "--source", "Documents/" + source, "--destination", destination])
        return code == 0 and os.path.exists(destination)

    def list_benchmarks(self):
        """Return every benchmark name registered by the app in registration order."""
        code, console = self._launch(["--benchmark_list_tests"], capture=True)
        if code != 0:
            raise SystemExit(f"{self.bundle_id} could not list its benchmarks:\n{console}")

        return [line.strip() for line in console.splitlines() if BENCHMARK_NAME.match(line.strip())]

    def run(self, arguments, show_console=False):
        """Run the app once and return its JSON report and sleep guard dict.

        The guard dict contains slept_seconds and deactivations. The caller decides when to refuse
        the run, as in sleep_guard.py.
        """
        code, console = self._launch(arguments, capture=not show_console)
        if code != 0:
            raise SystemExit(f"{self.bundle_id} on {self.udid} exited {code}:\n{console}")

        directory = tempfile.mkdtemp(prefix="joblet_device_run_")
        try:
            report_path = os.path.join(directory, "benchmark_results.json")
            guard_path = os.path.join(directory, "joblet_run_guard.json")

            # The app writes the guard after every run, so an absent guard indicates an incomplete run.
            if not self._copy_back("joblet_run_guard.json", guard_path):
                raise SystemExit(f"{self.bundle_id} wrote no run guard, so the run did not finish:\n"
                                 f"{console}")
            with open(guard_path) as handle:
                guard = json.load(handle)

            # A filter that matches no benchmarks leaves the report absent or empty.
            if not self._copy_back("benchmark_results.json", report_path):
                return None, guard
            with open(report_path) as handle:
                text = handle.read()
            return (json.loads(text) if text.strip() else None), guard
        finally:
            shutil.rmtree(directory, ignore_errors=True)


def _adb(serial, arguments, capture=True):
    """Run one adb command for one device and return its exit code and console text."""
    command = ["adb"] + (["-s", serial] if serial else []) + list(arguments)
    try:
        process = subprocess.run(command, capture_output=capture, text=True)
    except OSError:
        raise SystemExit("adb not found, add the Android SDK platform tools to your PATH")
    console = (process.stdout or "") + (process.stderr or "") if capture else ""
    return process.returncode, console


def _android_serials():
    """Return the serial of every reachable Android device, or an empty list if adb is absent."""
    if shutil.which("adb") is None:
        return []
    code, console = _adb(None, ["devices"])
    if code != 0:
        return []

    # Ignore unauthorized or offline entries from adb devices because they cannot execute commands.
    serials = []
    for line in console.splitlines()[1:]:
        fields = line.split()
        if len(fields) == 2 and fields[1] == "device":
            serials.append(fields[0])
    return serials


def _ios_device_count():
    """Return the count of reachable iOS devices, or 0 if xcrun is absent."""
    if shutil.which("xcrun") is None:
        return 0
    code, result, _ = _devicectl(["list", "devices", "--quiet"])
    if code != 0 or result is None:
        return 0
    return sum(1 for d in result.get("devices", [])
               if d.get("hardwareProperties", {}).get("platform") == "iOS"
               and d.get("hardwareProperties", {}).get("reality") == "physical"
               and d.get("connectionProperties", {}).get("pairingState") == "paired"
               and "transportType" in d.get("connectionProperties", {}))


def connect(selector, app=None):
    """Connect to the iOS or Android device named by selector, with an optional app or binary path.

    A selector that matches an adb serial or Android model selects Android. An empty selector
    accepts only one connected device across both platforms so the run never measures the wrong
    machine.
    """
    serials = _android_serials()
    if selector:
        if selector in serials:
            return android_device_t(selector, **({"binary": app} if app else {}))
        models = {serial: _adb(serial, ["shell", "getprop", "ro.product.model"])[1].strip()
                  for serial in serials}
        named = [serial for serial, model in models.items() if model == selector]
        if len(named) == 1:
            return android_device_t(named[0], **({"binary": app} if app else {}))
        return device_t(selector, **({"app": app} if app else {}))

    num_ios = _ios_device_count()
    if len(serials) + num_ios != 1:
        raise SystemExit(f"found {len(serials)} Android and {num_ios} iOS devices connected, "
                         "name one with --device")
    if serials:
        return android_device_t(serials[0], **({"binary": app} if app else {}))
    return device_t("", **({"app": app} if app else {}))


class android_device_t:
    """Represent one connected Android device and its adb benchmark executable.

    identity() returns the model, device code name, and SoC for machine-match checks, such as
    "Pixel 9 (tokay), Google Tensor G4". Because the binary runs from a shell, Android does not
    suspend it for background state, but it can still suspend when the screen turns off. The
    executable writes the same guard file as the iOS app to detect suspend.
    """

    def __init__(self, serial, binary=DEFAULT_ANDROID_BINARY):
        self.udid = serial
        self.name = serial
        self.app = binary
        self.bundle_id = os.path.basename(binary)
        self.model = self._getprop("ro.product.model")
        self.code_name = self._getprop("ro.product.device")
        self.soc = " ".join(part for part in (self._getprop("ro.soc.manufacturer"),
                                               self._getprop("ro.soc.model")) if part)

    def _getprop(self, name):
        code, console = _adb(self.udid, ["shell", "getprop", name])
        return console.strip() if code == 0 else ""

    def _shell(self, command, capture=True):
        """Run one shell command in the device directory with shared libraries loaded from there."""
        return _adb(self.udid, ["shell", f"cd {ANDROID_DEVICE_DIRECTORY} && LD_LIBRARY_PATH=. {command}"],
                    capture=capture)

    def identity(self):
        """Return the string checked against a platform document's machine-match marker."""
        return f"{self.model} ({self.code_name})" + (f", {self.soc}" if self.soc else "")

    def stamp(self, context=None):
        """Return a one-line device summary for table headers."""
        parts = [self.identity()]
        if context:
            if context.get("num_cpus"):
                parts.append(f"{context['num_cpus']} logical")
            if context.get("joblet_cache_line"):
                parts.append(f"{context['joblet_cache_line']} byte line")
        return ", ".join(parts)

    def install(self):
        """Push the locally built executable and adjacent shared libraries to the device."""
        if not os.path.isfile(self.app):
            raise SystemExit(f"{self.app} not found, build it with: "
                             "python3 make.py -compiler android -bench -build")

        # Push the C++ shared runtime and oneTBB library when present beside the executable.
        directory = os.path.dirname(self.app)
        files = [self.app] + sorted(os.path.join(directory, entry) for entry in os.listdir(directory)
                                    if entry.endswith(".so"))
        for arguments in (["shell", "mkdir", "-p", ANDROID_DEVICE_DIRECTORY],
                          ["push"] + files + [ANDROID_DEVICE_DIRECTORY]):
            code, console = _adb(self.udid, arguments)
            if code != 0:
                raise SystemExit(f"adb could not copy {self.app} to {self.udid}:\n{console}")

    def list_benchmarks(self):
        """Return every benchmark name registered by the executable in registration order."""
        code, console = self._shell(f"./{self.bundle_id} --benchmark_list_tests")
        if code != 0:
            raise SystemExit(f"{self.bundle_id} could not list its benchmarks:\n{console}")
        return [line.strip() for line in console.splitlines() if BENCHMARK_NAME.match(line.strip())]

    def run(self, arguments, show_console=False):
        """Run the executable once and return its JSON report and sleep guard dict."""
        report = f"{ANDROID_DEVICE_DIRECTORY}/benchmark_results.json"
        guard_file = f"{ANDROID_DEVICE_DIRECTORY}/joblet_run_guard.json"

        # Remove old output files first so a failed run cannot reuse stale results.
        # adb shell concatenates arguments into one shell string, so quote each argument.
        _adb(self.udid, ["shell", "rm", "-f", report, guard_file])
        command = " ".join([f"./{self.bundle_id}", f"--benchmark_out={report}",
                            "--benchmark_out_format=json"] + [shlex.quote(a) for a in arguments])
        code, console = self._shell(command, capture=not show_console)
        if code != 0:
            raise SystemExit(f"{self.bundle_id} on {self.udid} exited {code}:\n{console}")

        directory = tempfile.mkdtemp(prefix="joblet_device_run_")
        try:
            local_report = os.path.join(directory, "benchmark_results.json")
            local_guard = os.path.join(directory, "joblet_run_guard.json")

            # The executable writes the guard after every run, so an absent guard indicates an incomplete run.
            if _adb(self.udid, ["pull", guard_file, local_guard])[0] != 0 or not os.path.exists(local_guard):
                raise SystemExit(f"{self.bundle_id} wrote no run guard, so the run did not finish:\n"
                                 f"{console}")
            with open(local_guard) as handle:
                guard = json.load(handle)
            guard["platform"] = "android"

            # A filter that matches no benchmarks leaves the report absent or empty.
            if _adb(self.udid, ["pull", report, local_report])[0] != 0 or not os.path.exists(local_report):
                return None, guard
            with open(local_report) as handle:
                text = handle.read()
            return (json.loads(text) if text.strip() else None), guard
        finally:
            shutil.rmtree(directory, ignore_errors=True)

    def info(self):
        """Return Android device properties and CPU metadata for an archive."""
        return "\n".join(_adb(self.udid, ["shell", command])[1] for command in
                         ("getprop", "cat /proc/cpuinfo",
                          "grep . /sys/devices/system/cpu/cpu*/cpufreq/cpuinfo_max_freq",
                          "grep . /sys/devices/system/cpu/cpu*/cpu_capacity"))


def suspended(guard):
    """Return True if the device slept or left the foreground during the run."""
    # Use the same threshold as the host guard: clock adjustments stay below it and sleeps exceed it.
    from sleep_guard import SLEEP_SKEW_LIMIT_SECONDS
    return guard.get("slept_seconds", 0.0) > SLEEP_SKEW_LIMIT_SECONDS or guard.get("deactivations", 0) > 0


def suspension_lines(guard, tool):
    """Return the refusal explanation lines for a device sleep or background suspend."""
    if guard.get("platform") == "android":
        return [
            f"  The device was suspended for {guard.get('slept_seconds', 0.0):.0f}s during the run.",
            "",
            "  Android suspends the CPU when the screen turns off, even while adb runs the executable,",
            "  and a timed window keeps counting while no work is done. Keep the screen on for the",
            f"  whole run, for example with a longer screen timeout, and re-run {tool}.",
            "",
            "  Detected on the device, by the boot time clock, which counts a suspend, against the",
            "  monotonic clock, which does not.",
        ]
    return [
        f"  The device slept for {guard.get('slept_seconds', 0.0):.0f}s and left the foreground "
        f"{guard.get('deactivations', 0)} times during the run.",
        "",
        "  iOS suspends an app that is not in front, and a timed window keeps counting while the app",
        "  does no work. The app keeps the screen on, so a lock, a notification that was opened, or a",
        "  switch to another app is the likely cause. Leave the device alone and re-run "
        f"{tool}.",
        "",
        "  Detected on the device, by a clock that stops in sleep against one that does not, and by",
        "  the scene's own resign active callback.",
    ]
