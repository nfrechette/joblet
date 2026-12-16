#!/usr/bin/env python3
"""Collect the benchmark numbers for the HTML showcase and pack them into a zip archive."""

import argparse
import datetime
import json
import os
import re
import subprocess
import sys
import tempfile
import zipfile

BENCH_DIR = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, BENCH_DIR)

import device  # noqa: E402
import machine  # noqa: E402
import report  # noqa: E402

QUERIES = [
    (
        "steady",
        "(bm_scaling_local|bm_tbb_q_scaling_local)/.*weight:0/",
        ["items_per_second"],
    ),
    (
        "handoff",
        "(bm_scaling_steal|bm_tbb_q_scaling_steal|bm_tbb_task_scaling_steal)/",
        ["items_per_second"],
    ),
    (
        "occupancy",
        "bm_scaling_local/.*weight:0/.*priority:2/",
        ["best_ns_per_op"],
    ),
    (
        "oversubscription",
        "(bm_scaling_aliased|bm_tbb_q_scaling_aliased)/",
        ["best_ns_per_op"],
    ),
    (
        "task_graph",
        "bm_(task_graph/.*weight:0/.*batched:0|tbb_q_graph_dag/.*weight:0/)",
        ["traversal_us"],
    ),
    (
        "wide_graph",
        "bm_(task_graph_wide|tbb_q_graph_wide)/.*mix:0/",
        ["traversal_us"],
    ),
    (
        "fork_join",
        "bm_(fork_join/.*weight:0/.*aliased:0/batched:0|tbb_fork_join/.*weight:0/|tbb_q_fork_join/.*weight:0/)",
        ["traversal_us"],
    ),
]


def git_head():
    try:
        res = subprocess.run(
            ["git", "rev-parse", "--short", "HEAD"],
            capture_output=True,
            text=True,
            timeout=5,
        )
        return res.stdout.strip() if res.returncode == 0 else "unknown"
    except (OSError, subprocess.SubprocessError):
        return "unknown"


def best_by_keys(samples, fn_prefix, metric, filter_dict=None):
    """Return a dict from key tuple to best metric value for points that match prefix and filter."""
    out = {}
    for (fn, keys), metrics in samples.items():
        if not fn.startswith(fn_prefix):
            continue
        kdict = dict(keys)
        if filter_dict and any(kdict.get(k) != v for k, v in filter_dict.items()):
            continue
        vals = metrics.get(metric)
        if vals:
            out[keys] = report.pick_best(metric, vals)
    return out


def extract_steady(samples):
    def series_for(fn_prefix, filt):
        pts = best_by_keys(samples, fn_prefix, "items_per_second", filt)
        by_t = {int(dict(k)["threads"]): v for k, v in pts.items() if "threads" in dict(k)}
        return by_t

    joblet_norm = series_for("bm_scaling_local", {"priority": "2"})
    tbb_pt = series_for("bm_tbb_q_scaling_local", {"queues": "per_thread"})
    tbb_pp = series_for("bm_tbb_q_scaling_local", {"queues": "per_priority"})
    tbb_sh = series_for("bm_tbb_q_scaling_local", {"queues": "shared"})

    # bm_scaling_local sweeps joblets. Prefer joblets:64 when present so thread counts stay comparable.
    pts_joblet = best_by_keys(samples, "bm_scaling_local", "items_per_second", {"priority": "2"})
    joblet_by_t = {}
    for keys, val in pts_joblet.items():
        kd = dict(keys)
        t = int(kd["threads"])
        j = int(kd.get("joblets", "64"))
        if t not in joblet_by_t or j == 64:
            joblet_by_t[t] = (j, val)
    joblet_norm = {t: v for t, (_, v) in joblet_by_t.items()}

    threads = sorted(joblet_norm.keys())
    return {
        "xLabels": [str(t) for t in threads],
        "threads": threads,
        "series": [
            {"name": "Joblet (lockfree tree)", "color": "var(--chart-1)", "values": [joblet_norm.get(t, 0) for t in threads]},
            {"name": "TBB queue per thread", "color": "var(--chart-2)", "values": [tbb_pt.get(t, 0) for t in threads]},
            {"name": "TBB queue per priority", "color": "var(--chart-3)", "values": [tbb_pp.get(t, 0) for t in threads]},
            {"name": "TBB shared queue", "color": "var(--chart-4)", "values": [tbb_sh.get(t, 0) for t in threads]},
        ],
    }


def extract_handoff(samples):
    def by_consumers(fn_prefix, filt=None):
        pts = best_by_keys(samples, fn_prefix, "items_per_second", filt)
        return {int(dict(k)["consumers"]): v for k, v in pts.items() if "consumers" in dict(k)}

    j_map = by_consumers("bm_scaling_steal")
    pt_map = by_consumers("bm_tbb_q_scaling_steal", {"queues": "per_thread"})
    sh_map = by_consumers("bm_tbb_q_scaling_steal", {"queues": "shared"})
    task_map = by_consumers("bm_tbb_task_scaling_steal", {"batch": "131072"})
    if not task_map:
        task_map = by_consumers("bm_tbb_task_scaling_steal")

    consumers = sorted(j_map.keys())
    return {
        "xLabels": [str(c) for c in consumers],
        "series": [
            {"name": "Joblet (lockfree tree)", "color": "var(--chart-1)", "values": [j_map.get(c, 0) for c in consumers]},
            {"name": "TBB queue per thread", "color": "var(--chart-2)", "values": [pt_map.get(c, 0) for c in consumers]},
            {"name": "TBB shared queue", "color": "var(--chart-4)", "values": [sh_map.get(c, 0) for c in consumers]},
            {"name": "TBB tasks (batch 131072)", "color": "var(--chart-3)", "values": [task_map.get(c, 0) for c in consumers]},
        ],
    }


def extract_occupancy(samples):
    pts = best_by_keys(samples, "bm_scaling_local", "best_ns_per_op", {"priority": "2"})
    max_t = max((int(dict(k)["threads"]) for k in pts), default=1)
    at_max = {int(dict(k)["joblets"]): v for k, v in pts.items() if int(dict(k)["threads"]) == max_t}
    if 1 in at_max and 16 in at_max and at_max[1] > 0:
        pct = ((at_max[16] - at_max[1]) / at_max[1]) * 100.0
        return round(max(0.0, pct), 1)
    return None


def extract_oversubscription(samples):
    j_pts = best_by_keys(samples, "bm_scaling_aliased", "best_ns_per_op", {"resident": "64"})
    if not j_pts:
        j_pts = best_by_keys(samples, "bm_scaling_aliased", "best_ns_per_op")
    q_pts = best_by_keys(samples, "bm_tbb_q_scaling_aliased/queues:per_thread", "best_ns_per_op", {"resident": "64"})
    if not q_pts:
        q_pts = best_by_keys(samples, "bm_tbb_q_scaling_aliased/queues:per_thread", "best_ns_per_op")

    j_by_s = {int(dict(k)["subtrees"]): v for k, v in j_pts.items() if "subtrees" in dict(k)}
    q_by_s = {int(dict(k)["queues" if "queues" in dict(k) and dict(k)["queues"].isdigit() else "subtrees"]): v
              for k, v in q_pts.items()}

    subtrees = sorted(j_by_s.keys(), reverse=True)
    max_s = subtrees[0] if subtrees else 1
    labels = [f"{max(1, max_s // s)}T/unit ({s})" for s in subtrees]
    return {
        "xLabels": labels,
        "series": [
            {"name": "Joblet (lockfree tree)", "color": "var(--chart-1)", "values": [j_by_s.get(s, 0) for s in subtrees]},
            {"name": "TBB queue per thread", "color": "var(--chart-2)", "values": [q_by_s.get(s, 0) for s in subtrees]},
        ],
    }


def extract_task_graph(samples):
    shapes = ["independent", "stencil", "all_to_all", "random"]
    j_pts = best_by_keys(samples, "bm_task_graph", "traversal_us")
    pt_pts = best_by_keys(samples, "bm_tbb_q_graph_dag", "traversal_us", {"queues": "per_thread"})
    pp_pts = best_by_keys(samples, "bm_tbb_q_graph_dag", "traversal_us", {"queues": "per_priority"})

    threads_list = sorted({int(dict(k)["threads"]) for k in j_pts if int(dict(k)["threads"]) > 1})
    by_t = {}
    for t in threads_list:
        def vals(pts):
            m = {int(dict(k)["shape"]): v for k, v in pts.items() if int(dict(k)["threads"]) == t}
            return [m.get(i, 0) for i in range(4)]

        by_t[f"t{t}"] = {
            "desc": f"Best traversal time in microseconds at {t} threads, weight 0 (lower is better)",
            "shapes": shapes,
            "series": [
                {"name": "Joblet (lockfree tree)", "color": "var(--chart-1)", "values": vals(j_pts)},
                {"name": "TBB queue per thread", "color": "var(--chart-2)", "values": vals(pt_pts)},
                {"name": "TBB queue per priority", "color": "var(--chart-3)", "values": vals(pp_pts)},
            ],
        }
    return by_t


def extract_wide_graph(samples):
    shapes = ["independent", "stencil", "all_to_all", "random"]
    j_pts = best_by_keys(samples, "bm_task_graph_wide", "traversal_us")
    pt_pts = best_by_keys(samples, "bm_tbb_q_graph_wide", "traversal_us", {"queues": "per_thread"})
    pp_pts = best_by_keys(samples, "bm_tbb_q_graph_wide", "traversal_us", {"queues": "per_priority"})

    threads_list = sorted({int(dict(k)["threads"]) for k in j_pts})
    by_t = {}
    for t in threads_list:
        def vals(pts):
            m = {
                int(dict(k)["shape"]): v
                for k, v in pts.items()
                if int(dict(k)["threads"]) == t and int(dict(k)["subtrees"]) == t
            }
            return [m.get(i, 0) for i in range(4)]

        by_t[f"t{t}"] = {
            "desc": f"8192 wide x 4 deep (all_to_all 512x64) at {t} threads, weight 0 (lower is better)",
            "categories": shapes,
            "series": [
                {"name": "Joblet (lockfree tree)", "color": "var(--chart-1)", "values": vals(j_pts)},
                {"name": "TBB queue per thread", "color": "var(--chart-2)", "values": vals(pt_pts)},
                {"name": "TBB queue per priority", "color": "var(--chart-3)", "values": vals(pp_pts)},
            ],
        }
    return by_t


def extract_fork_join(samples):
    j_pts = best_by_keys(samples, "bm_fork_join", "traversal_us")
    tbb_pts = best_by_keys(samples, "bm_tbb_fork_join", "traversal_us")
    pt_pts = best_by_keys(samples, "bm_tbb_q_fork_join", "traversal_us", {"queues": "per_thread"})
    pp_pts = best_by_keys(samples, "bm_tbb_q_fork_join", "traversal_us", {"queues": "per_priority"})

    threads_list = sorted({int(dict(k)["threads"]) for k in j_pts if int(dict(k)["threads"]) > 1})
    combos = [("0", "2"), ("0", "8"), ("1", "2"), ("1", "8")]
    by_t = {}
    for t in threads_list:
        def vals(pts):
            m = {(dict(k)["shape"], dict(k)["branching"]): v for k, v in pts.items() if int(dict(k)["threads"]) == t}
            return [m.get(c, 0) for c in combos]

        by_t[f"t{t}"] = {
            "desc": f"Traversal time in microseconds at {t} threads, weight 0 (lower is better)",
            "shapes": ["bal b=2", "bal b=8", "unbal b=2", "unbal b=8"],
            "series": [
                {"name": "Joblet (lockfree tree)", "color": "var(--chart-1)", "values": vals(j_pts)},
                {"name": "TBB task_group", "color": "var(--chart-4)", "values": vals(tbb_pts)},
                {"name": "TBB queue per thread", "color": "var(--chart-2)", "values": vals(pt_pts)},
                {"name": "TBB queue per priority", "color": "var(--chart-3)", "values": vals(pp_pts)},
            ],
        }
    return by_t


def main():
    parser = argparse.ArgumentParser(description="Collect showcase benchmark numbers for one machine into a zip.")
    parser.add_argument("out_zip", help="Output .zip path (e.g. showcase_m1_max.zip)")
    parser.add_argument("--rounds", type=int, default=3, help="Interleaved rounds per query (default: 3)")
    parser.add_argument("--binary", help="Path to joblet_bench binary")
    parser.add_argument("--device", nargs="?", const="", help="Measure a connected iOS or Android device")
    parser.add_argument("--app", help="Path to device app bundle or executable")
    parser.add_argument("--label", help="Short display label for this machine (defaults to CPU brand)")
    parser.add_argument("--dry-run", action="store_true", help="Print the benchmark queries and exit")
    args = parser.parse_args()

    if args.dry_run:
        for name, filt, metrics in QUERIES:
            print(f"{name}: filter={filt!r} metrics={','.join(metrics)} rounds={args.rounds}")
        return

    if args.device is not None:
        target = device.connect(args.device, args.app)
        target.install()
    else:
        target = args.binary or report.DEFAULT_BINARY

    all_samples = {}
    all_errors = []
    context = {}

    with tempfile.TemporaryDirectory() as tmpdir:
        rounds_dir = os.path.join(tmpdir, "rounds")
        os.makedirs(rounds_dir, exist_ok=True)

        for name, filt, metrics in QUERIES:
            print(f"[showcase_collect] Running {name} (rounds={args.rounds})...", flush=True)
            samples, errors, ctx = report.collect(target, filt, [], args.rounds, metrics)
            if ctx:
                context = ctx
            all_samples[name] = samples
            all_errors.extend(errors)
            report.save_rounds(os.path.join(rounds_dir, f"{name}.json"), samples, errors, ctx, args.rounds)

        brand = context.get("machine_name") or machine.cpu_brand() or "Unknown Machine"
        label = args.label or brand
        manifest = {
            "machine": brand,
            "label": label,
            "date": datetime.date.today().isoformat(),
            "isa": context.get("joblet_isa", "n/a"),
            "num_cpus": context.get("num_cpus"),
            "git_commit": git_head(),
            "rounds": args.rounds,
            "errors": all_errors,
            "steady": extract_steady(all_samples["steady"]),
            "handoff": extract_handoff(all_samples["handoff"]),
            "occupancy_pct": extract_occupancy(all_samples["occupancy"]),
            "oversubscription": extract_oversubscription(all_samples["oversubscription"]),
            "task_graph": extract_task_graph(all_samples["task_graph"]),
            "wide_graph": extract_wide_graph(all_samples["wide_graph"]),
            "fork_join": extract_fork_join(all_samples["fork_join"]),
        }

        manifest_path = os.path.join(tmpdir, "manifest.json")
        with open(manifest_path, "w") as f:
            json.dump(manifest, f, indent=2)

        out_abs = os.path.abspath(args.out_zip)
        os.makedirs(os.path.dirname(out_abs) or ".", exist_ok=True)
        with zipfile.ZipFile(out_abs, "w", compression=zipfile.ZIP_DEFLATED) as zf:
            zf.write(manifest_path, "manifest.json")
            for fname in sorted(os.listdir(rounds_dir)):
                zf.write(os.path.join(rounds_dir, fname), os.path.join("rounds", fname))

    print(f"[showcase_collect] Wrote {args.out_zip} ({len(all_errors)} errors)", flush=True)


if __name__ == "__main__":
    main()
