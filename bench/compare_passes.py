#!/usr/bin/env python3
# Compare two passes of machine_pass.py cell by cell from their rounds files.
#
# Usage: bench/compare_passes.py <old pass>/rounds <new pass>/rounds <out file.tsv>
#
# Each cell uses the best round for a (table, function, keys, metric) tuple, with the same
# direction that report.py uses. The script skips descriptive metrics and latency maximums because
# no round is the best round for them. The summary separates joblet from rival arms because rival
# arms act as the control. A library change moves only joblet, while machine state moves both.

import json
import os
import statistics
import sys

old_dir, new_dir, out_path = sys.argv[1:4]
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import report


def best(metric, values):
    values = [v for v in values if v is not None]
    if not values:
        return None
    return max(values) if metric in report.HIGHER_IS_BETTER else min(values)


def cells(path):
    result = {}
    with open(path) as handle:
        document = json.load(handle)
    for sample in document["samples"]:
        keys = ",".join(f"{k}:{v}" for k, v in sample["keys"])
        for metric, values in sample["metrics"].items():
            if metric in report.DESCRIPTIVE or metric.startswith("max"):
                continue
            value = best(metric, values)
            if value:
                result[(sample["function"], keys, metric)] = value
    return result


def is_joblet(function):
    return not (function.startswith("bm_tbb") or function.startswith("bm_wc"))


def is_spread(metric):
    # Spread and coverage values sit near zero on most rows, so their ratio is noise rather than speed.
    return metric.endswith("_cv") or "coverage" in metric


rows = []
for name in sorted(os.listdir(new_dir)):
    old_path = os.path.join(old_dir, name)
    if not os.path.exists(old_path):
        continue
    old_cells, new_cells = cells(old_path), cells(os.path.join(new_dir, name))
    for key in sorted(set(old_cells) & set(new_cells)):
        function, keys, metric = key
        old, new = old_cells[key], new_cells[key]
        # Positive gain means the new pass is better, regardless of metric direction.
        gain = new / old - 1 if metric in report.HIGHER_IS_BETTER else old / new - 1
        rows.append((name[:-5], function, keys, metric, old, new, gain))

with open(out_path, "w") as out:
    out.write("table\tfunction\tkeys\tmetric\told\tnew\tgain_pct\tarm\n")
    for table, function, keys, metric, old, new, gain in rows:
        arm = "joblet" if is_joblet(function) else "rival"
        out.write(f"{table}\t{function}\t{keys}\t{metric}\t{old:.6g}\t{new:.6g}\t{gain * 100:+.1f}\t{arm}\n")

print("time and throughput cells, positive is better for the new pass:")
for arm in ("joblet", "rival"):
    gains = sorted(r[6] * 100 for r in rows if is_joblet(r[1]) == (arm == "joblet") and not is_spread(r[3]))
    if not gains:
        print(f"  {arm}: none")
        continue
    n = len(gains)
    print(f"  {arm}: {n} cells, median {statistics.median(gains):+.1f}%, "
          f"10th to 90th percentile {gains[n // 10]:+.1f}% to {gains[9 * n // 10]:+.1f}%, "
          f"faster by >3%: {sum(g > 3 for g in gains)}, slower by >3%: {sum(g < -3 for g in gains)}")
print(f"every cell: {out_path}")
