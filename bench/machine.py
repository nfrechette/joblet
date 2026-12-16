#!/usr/bin/env python3

# Copyright Nicholas Frechette

"""Identify the host machine and read platform document markers.

docs/benchmark.md is the contract and holds no numbers. Every table lives in a document for the
machine that produced it. A table from one machine pasted into another machine's document looks
valid because the numbers differ by less than one sweep range.

To prevent mix-ups, report.py prints the machine identity above every table, and regen.py selects
the platform document from the host. The identity is the CPU brand string, which is fast to read on
every supported platform. The physical cache line size travels with it because k_false_sharing_size
depends on it.

Each platform document also declares the instruction set level of the binary. The ISA level moves
every number in the document without a visible column. The host provides the machine identity, and
the benchmark binary provides the ISA level.
"""

import os
import re
import subprocess

# HTML comment in a platform document that declares its host machine regex.
# regen.py refuses to run a document whose marker does not match the host.
MARKER = re.compile(r"<!--\s*machine-match:\s*(.+?)\s*-->")

# HTML comment in a platform document that declares its binary ISA level.
# regen.py refuses to measure into a document whose ISA level differs from the binary.
# An arm64 document declares "n/a" because arm64 has no ISA levels here.
ISA_MARKER = re.compile(r"<!--\s*isa-match:\s*(.+?)\s*-->")

# Placeholder value for a platform document that nobody has filled in yet.
UNSET = "FIXME"


def _first_line(command):
    try:
        result = subprocess.run(command, capture_output=True, text=True, timeout=5)
    except (OSError, subprocess.SubprocessError):
        return ""
    if result.returncode != 0 or not result.stdout.strip():
        return ""
    return result.stdout.strip().splitlines()[0].strip()


def cpu_brand():
    """Return the CPU brand string, or an empty string if the host cannot report it."""
    brand = _first_line(["sysctl", "-n", "machdep.cpu.brand_string"])
    if brand:
        return brand

    try:
        with open("/proc/cpuinfo") as info:
            for line in info:
                if line.startswith("model name"):
                    return line.split(":", 1)[1].strip()
    except OSError:
        pass

    # Native Win32 Python cannot read MSYS2's emulated /proc/cpuinfo.
    # The Windows registry holds the CPU brand string that native tools read.
    if os.name == "nt":
        try:
            import winreg
            key = winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE,
                                  r"HARDWARE\DESCRIPTION\System\CentralProcessor\0")
            value, _ = winreg.QueryValueEx(key, "ProcessorNameString")
            return value.strip()
        except OSError:
            pass

    return ""


def _windows_cache_line_size():
    """Return the L1 data cache line size in bytes via GetLogicalProcessorInformation.

    WMI Win32_CacheMemory.BlockSize reports 1024 for L1 on some systems, so this function reads the
    OS cache descriptor directly.
    """
    import ctypes
    from ctypes import wintypes

    class cache_descriptor_t(ctypes.Structure):
        _fields_ = [("Level", ctypes.c_ubyte), ("Associativity", ctypes.c_ubyte),
                    ("LineSize", wintypes.WORD), ("Size", wintypes.DWORD), ("Type", ctypes.c_uint)]

    class union_t(ctypes.Union):
        _fields_ = [("ProcessorCore", ctypes.c_ubyte * 4), ("NumaNode", ctypes.c_ubyte * 4),
                    ("Cache", cache_descriptor_t), ("Reserved", ctypes.c_ulonglong * 2)]

    # ctypes has no ULONG_PTR type, so match the pointer width of this Python interpreter.
    ulong_ptr = ctypes.c_ulonglong if ctypes.sizeof(ctypes.c_void_p) == 8 else ctypes.c_ulong

    class information_t(ctypes.Structure):
        _fields_ = [("ProcessorMask", ulong_ptr), ("Relationship", ctypes.c_uint),
                    ("Info", union_t)]

    k_relation_cache = 2
    length = wintypes.DWORD(0)
    ctypes.windll.kernel32.GetLogicalProcessorInformation(None, ctypes.byref(length))
    if length.value == 0:
        return 0

    count = length.value // ctypes.sizeof(information_t)
    buffer = (information_t * count)()
    if not ctypes.windll.kernel32.GetLogicalProcessorInformation(ctypes.byref(buffer),
                                                                 ctypes.byref(length)):
        return 0

    for entry in buffer:
        if entry.Relationship == k_relation_cache and entry.Info.Cache.Level == 1:
            if entry.Info.Cache.LineSize > 0:
                return int(entry.Info.Cache.LineSize)
    return 0


def cache_line_size():
    """Return the physical cache line size in bytes, or 0. This is not k_false_sharing_size."""
    for command in (["sysctl", "-n", "hw.cachelinesize"], ["getconf", "LEVEL1_DCACHE_LINESIZE"]):
        value = _first_line(command)
        if value.isdigit() and int(value) > 0:
            return int(value)

    if os.name == "nt":
        try:
            return _windows_cache_line_size()
        except (OSError, AttributeError, ValueError):
            pass

    return 0


def logical_cpus():
    return os.cpu_count() or 0


def stamp():
    """Return a one-line machine summary for table headers."""
    parts = [cpu_brand() or "unknown CPU", f"{logical_cpus()} logical"]
    line = cache_line_size()
    if line:
        parts.append(f"{line} byte line")
    return ", ".join(parts)


def _document_head(path):
    """Read the first 4096 bytes of a document to search for header markers.

    Markers belong near the top of the file. This limit prevents matches against regex examples
    quoted in prose further down.
    """
    try:
        with open(path) as document:
            return document.read(4096)
    except OSError:
        return None


def document_marker(path):
    """Return the machine-match regex declared in a platform document, or None."""
    head = _document_head(path)
    if head is None:
        return None

    found = MARKER.search(head)
    return found.group(1) if found else None


def document_isa_marker(path):
    """Return the isa-match level declared in a platform document, or None."""
    head = _document_head(path)
    if head is None:
        return None

    found = ISA_MARKER.search(head)
    return found.group(1) if found else None


def matches_host(pattern, brand=None):
    """Return True if the declared machine pattern matches the current host CPU brand."""
    if not pattern or UNSET in pattern:
        return False

    brand = cpu_brand() if brand is None else brand
    if not brand:
        return False

    try:
        return re.search(pattern, brand, re.IGNORECASE) is not None
    except re.error:
        return False
