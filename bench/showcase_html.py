#!/usr/bin/env python3
"""Build the interactive HTML showcase from a folder of machine benchmark .zip archives."""

import argparse
import glob
import json
import os
import re
import zipfile


HTML_TEMPLATE = r"""<!DOCTYPE html>
<html lang="en">
<head>
  <meta charset="UTF-8" />
  <meta name="viewport" content="width=device-width, initial-scale=1.0" />
  <title>Joblet -- Lockfree Tree Highlights</title>
  <script src="https://www.gstatic.com/antigravity/web/dev/tailwindcss.min.js"></script>
  <script>
    (function initThemeFallback() {
      const root = document.documentElement;
      if (getComputedStyle(root).getPropertyValue("--background").trim()) return;
      const dark = window.matchMedia && window.matchMedia("(prefers-color-scheme: dark)").matches;
      const palette = dark ? {
        "--background": "#0f172a",
        "--card": "#1e293b",
        "--border": "#334155",
        "--foreground": "#f8fafc",
        "--muted-foreground": "#94a3b8",
        "--primary": "#38bdf8",
        "--primary-foreground": "#0f172a",
        "--success": "#34d399",
        "--warning": "#fbbf24",
        "--chart-1": "#38bdf8",
        "--chart-2": "#f472b6",
        "--chart-3": "#a78bfa",
        "--chart-4": "#fb923c"
      } : {
        "--background": "#f8fafc",
        "--card": "#ffffff",
        "--border": "#e2e8f0",
        "--foreground": "#0f172a",
        "--muted-foreground": "#475569",
        "--primary": "#2563eb",
        "--primary-foreground": "#ffffff",
        "--success": "#059669",
        "--warning": "#d97706",
        "--chart-1": "#2563eb",
        "--chart-2": "#e11d48",
        "--chart-3": "#7c3aed",
        "--chart-4": "#d97706"
      };
      Object.entries(palette).forEach(([k, v]) => root.style.setProperty(k, v));
    })();
  </script>
</head>
<body class="bg-[var(--background)] text-[var(--foreground)] antialiased m-0 p-4 sm:p-6">
  <div class="max-w-5xl mx-auto space-y-6">

    <!-- Header -->
    <header class="bg-[var(--card)] border border-[var(--border)] rounded-xl p-5 sm:p-6 flex flex-col sm:flex-row sm:items-center sm:justify-between gap-4">
      <div class="space-y-1.5">
        <div class="flex flex-wrap items-center gap-2">
          <h1 class="text-xl sm:text-2xl font-semibold tracking-tight text-[var(--foreground)]">Joblet</h1>
          <span class="text-xs font-medium px-2.5 py-0.5 rounded-full bg-[var(--primary)] text-[var(--primary-foreground)]">Lockfree Tree</span>
        </div>
        <p class="text-sm text-[var(--muted-foreground)] max-w-2xl">
          Real-time task management built on a lockfree tree. The caller controls item creation, memory placement, and dispatch with zero heap allocation in the core.
        </p>
      </div>

      <!-- Machine Toggle -->
      <div class="flex flex-col items-start sm:items-end gap-1.5 shrink-0">
        <div id="machine-buttons" class="inline-flex flex-wrap rounded-lg border border-[var(--border)] bg-[var(--background)] p-1 text-xs" role="group" aria-label="Select machine"></div>
        <span id="machine-note" class="text-xs text-[var(--muted-foreground)]"></span>
      </div>
    </header>

    <!-- Key Metrics Strip -->
    <section class="grid grid-cols-2 lg:grid-cols-4 gap-3 sm:gap-4" aria-label="Key metrics">
      <div class="bg-[var(--card)] border border-[var(--border)] rounded-xl p-4 space-y-1">
        <div class="text-xs text-[var(--muted-foreground)]">Steady-state scale</div>
        <div id="kpi-scale" class="text-2xl font-semibold tabular-nums text-[var(--foreground)]"></div>
        <div id="kpi-scale-sub" class="text-xs text-[var(--muted-foreground)]"></div>
      </div>

      <div class="bg-[var(--card)] border border-[var(--border)] rounded-xl p-4 space-y-1">
        <div class="text-xs text-[var(--muted-foreground)]">16x population cost</div>
        <div id="kpi-occ" class="text-2xl font-semibold tabular-nums text-[var(--foreground)]"></div>
        <div class="text-xs text-[var(--muted-foreground)]">Cost stays flat as work grows</div>
      </div>

      <div class="bg-[var(--card)] border border-[var(--border)] rounded-xl p-4 space-y-1">
        <div class="text-xs text-[var(--muted-foreground)]">Oversubscription cost</div>
        <div id="kpi-over" class="text-2xl font-semibold tabular-nums text-[var(--foreground)]"></div>
        <div id="kpi-over-sub" class="text-xs text-[var(--muted-foreground)]"></div>
      </div>

      <div class="bg-[var(--card)] border border-[var(--border)] rounded-xl p-4 space-y-1">
        <div class="text-xs text-[var(--muted-foreground)]">Fairness coverage</div>
        <div class="text-2xl font-semibold tabular-nums text-[var(--success)]">100%</div>
        <div class="text-xs text-[var(--muted-foreground)]">Zero starved rows across machines</div>
      </div>
    </section>

    <!-- TBB Baselines Legend -->
    <section class="bg-[var(--card)] border border-[var(--border)] rounded-xl p-5 space-y-3">
      <div class="flex flex-wrap items-baseline justify-between gap-2">
        <h2 class="text-base font-semibold text-[var(--foreground)]">oneTBB baselines in the charts</h2>
        <span class="text-xs text-[var(--muted-foreground)]">Each baseline adds locality or priority order on top of oneTBB</span>
      </div>
      <div class="grid grid-cols-1 sm:grid-cols-2 lg:grid-cols-4 gap-3 text-xs">
        <div class="border border-[var(--border)] rounded-lg p-3 bg-[var(--background)] space-y-1">
          <div class="flex items-center gap-1.5 font-semibold text-[var(--foreground)]">
            <span class="w-2.5 h-2.5 rounded-sm inline-block shrink-0" style="background-color:var(--chart-4)"></span>
            <span>TBB shared queue</span>
          </div>
          <p class="text-[var(--muted-foreground)]">One concurrent queue shared by all threads. No locality and no priorities.</p>
        </div>
        <div class="border border-[var(--border)] rounded-lg p-3 bg-[var(--background)] space-y-1">
          <div class="flex items-center gap-1.5 font-semibold text-[var(--foreground)]">
            <span class="w-2.5 h-2.5 rounded-sm inline-block shrink-0" style="background-color:var(--chart-2)"></span>
            <span>TBB queue per thread</span>
          </div>
          <p class="text-[var(--muted-foreground)]">One concurrent queue for each thread, with neighbor steal when empty. Adds locality, no priorities.</p>
        </div>
        <div class="border border-[var(--border)] rounded-lg p-3 bg-[var(--background)] space-y-1">
          <div class="flex items-center gap-1.5 font-semibold text-[var(--foreground)]">
            <span class="w-2.5 h-2.5 rounded-sm inline-block shrink-0" style="background-color:var(--chart-3)"></span>
            <span>TBB queue per priority</span>
          </div>
          <p class="text-[var(--muted-foreground)]">Four concurrent queues for each thread, scanned in strict priority order from highest to lowest.</p>
        </div>
        <div class="border border-[var(--border)] rounded-lg p-3 bg-[var(--background)] space-y-1">
          <div class="flex items-center gap-1.5 font-semibold text-[var(--foreground)]">
            <span class="w-2.5 h-2.5 rounded-sm inline-block shrink-0" style="background-color:var(--chart-4)"></span>
            <span>TBB task_group</span>
          </div>
          <p class="text-[var(--muted-foreground)]">Work-stealing deques via task_arena and task_group for fork/join trees. No per-task priorities.</p>
        </div>
      </div>
    </section>

    <!-- Charts Grid: Steady-State + One Producer, N Consumers -->
    <div class="grid grid-cols-1 lg:grid-cols-2 gap-4">

      <section class="bg-[var(--card)] border border-[var(--border)] rounded-xl p-5 space-y-3">
        <div class="flex flex-wrap items-start justify-between gap-2">
          <div>
            <h2 class="text-base font-semibold text-[var(--foreground)]">Steady-state throughput</h2>
            <p class="text-xs text-[var(--muted-foreground)]">Throughput in ops/sec at weight 0 (higher is better)</p>
          </div>
          <div class="inline-flex rounded-md border border-[var(--border)] bg-[var(--background)] p-0.5 text-xs">
            <button id="steady-lin" type="button" class="px-2 py-1 rounded font-medium">Linear</button>
            <button id="steady-log" type="button" class="px-2 py-1 rounded font-medium">Log10</button>
          </div>
        </div>
        <div id="steady-legend" class="flex flex-wrap gap-x-4 gap-y-1 text-xs"></div>
        <div id="steady-chart" class="w-full overflow-x-auto"></div>
        <p id="steady-footnote" class="text-xs text-[var(--muted-foreground)] border-t border-[var(--border)] pt-2.5"></p>
      </section>

      <section class="bg-[var(--card)] border border-[var(--border)] rounded-xl p-5 space-y-3">
        <div class="flex flex-wrap items-start justify-between gap-2">
          <div>
            <h2 class="text-base font-semibold text-[var(--foreground)]">One producer, N consumers</h2>
            <p class="text-xs text-[var(--muted-foreground)]">Seeded handoff throughput in ops/sec by consumer count (higher is better)</p>
          </div>
          <div class="inline-flex rounded-md border border-[var(--border)] bg-[var(--background)] p-0.5 text-xs">
            <button id="handoff-lin" type="button" class="px-2 py-1 rounded font-medium">Linear</button>
            <button id="handoff-log" type="button" class="px-2 py-1 rounded font-medium">Log10</button>
          </div>
        </div>
        <div id="handoff-legend" class="flex flex-wrap gap-x-4 gap-y-1 text-xs"></div>
        <div id="handoff-chart" class="w-full overflow-x-auto"></div>
        <p id="handoff-footnote" class="text-xs text-[var(--muted-foreground)] border-t border-[var(--border)] pt-2.5"></p>
      </section>

    </div>

    <!-- Chart 3: Oversubscription -->
    <section class="bg-[var(--card)] border border-[var(--border)] rounded-xl p-5 space-y-3">
      <div class="flex flex-wrap items-start justify-between gap-2">
        <div>
          <h2 class="text-base font-semibold text-[var(--foreground)]">Oversubscription cost</h2>
          <p class="text-xs text-[var(--muted-foreground)]">ns/op at 64 items/thread as threads share fewer units (lower is better)</p>
        </div>
        <div class="inline-flex rounded-md border border-[var(--border)] bg-[var(--background)] p-0.5 text-xs">
          <button id="over-log" type="button" class="px-2 py-1 rounded font-medium">Log10</button>
          <button id="over-lin" type="button" class="px-2 py-1 rounded font-medium">Linear</button>
        </div>
      </div>
      <div id="over-legend" class="flex flex-wrap gap-x-4 gap-y-1 text-xs"></div>
      <div id="over-chart" class="w-full overflow-x-auto"></div>
      <p id="over-footnote" class="text-xs text-[var(--muted-foreground)] border-t border-[var(--border)] pt-2.5"></p>
    </section>

    <!-- Task-Graph Shapes Legend -->
    <section class="bg-[var(--card)] border border-[var(--border)] rounded-xl p-5 space-y-3">
      <div class="flex flex-wrap items-baseline justify-between gap-2">
        <h2 class="text-base font-semibold text-[var(--foreground)]">Task-graph shapes</h2>
        <span class="text-xs text-[var(--muted-foreground)]">Each pattern runs 32,769 nodes in layers from source to sink</span>
      </div>
      <div class="grid grid-cols-1 sm:grid-cols-2 lg:grid-cols-4 gap-3 text-xs">
        <div class="border border-[var(--border)] rounded-lg p-3 bg-[var(--background)] space-y-2">
          <div class="font-semibold text-[var(--foreground)]">independent</div>
          <svg viewBox="0 0 140 52" class="w-full h-12" role="img" aria-label="independent graph shape">
            <line x1="20" y1="12" x2="20" y2="40" stroke="var(--chart-1)" stroke-width="1.75" />
            <line x1="53" y1="12" x2="53" y2="40" stroke="var(--chart-1)" stroke-width="1.75" />
            <line x1="87" y1="12" x2="87" y2="40" stroke="var(--chart-1)" stroke-width="1.75" />
            <line x1="120" y1="12" x2="120" y2="40" stroke="var(--chart-1)" stroke-width="1.75" />
            <circle cx="20" cy="12" r="4" fill="var(--foreground)" /><circle cx="53" cy="12" r="4" fill="var(--foreground)" />
            <circle cx="87" cy="12" r="4" fill="var(--foreground)" /><circle cx="120" cy="12" r="4" fill="var(--foreground)" />
            <circle cx="20" cy="40" r="4" fill="var(--chart-1)" /><circle cx="53" cy="40" r="4" fill="var(--chart-1)" />
            <circle cx="87" cy="40" r="4" fill="var(--chart-1)" /><circle cx="120" cy="40" r="4" fill="var(--chart-1)" />
          </svg>
          <p class="text-[var(--muted-foreground)]">One edge per node. Each column runs on its own without cross-column waits.</p>
        </div>
        <div class="border border-[var(--border)] rounded-lg p-3 bg-[var(--background)] space-y-2">
          <div class="font-semibold text-[var(--foreground)]">stencil</div>
          <svg viewBox="0 0 140 52" class="w-full h-12" role="img" aria-label="stencil graph shape">
            <line x1="20" y1="12" x2="20" y2="40" stroke="var(--border)" stroke-width="1.25" />
            <line x1="20" y1="12" x2="53" y2="40" stroke="var(--chart-1)" stroke-width="1.5" />
            <line x1="53" y1="12" x2="20" y2="40" stroke="var(--border)" stroke-width="1.25" />
            <line x1="53" y1="12" x2="53" y2="40" stroke="var(--chart-1)" stroke-width="1.5" />
            <line x1="53" y1="12" x2="87" y2="40" stroke="var(--border)" stroke-width="1.25" />
            <line x1="87" y1="12" x2="53" y2="40" stroke="var(--chart-1)" stroke-width="1.5" />
            <line x1="87" y1="12" x2="87" y2="40" stroke="var(--border)" stroke-width="1.25" />
            <line x1="87" y1="12" x2="120" y2="40" stroke="var(--border)" stroke-width="1.25" />
            <line x1="120" y1="12" x2="87" y2="40" stroke="var(--border)" stroke-width="1.25" />
            <line x1="120" y1="12" x2="120" y2="40" stroke="var(--border)" stroke-width="1.25" />
            <circle cx="20" cy="12" r="4" fill="var(--foreground)" /><circle cx="53" cy="12" r="4" fill="var(--foreground)" />
            <circle cx="87" cy="12" r="4" fill="var(--foreground)" /><circle cx="120" cy="12" r="4" fill="var(--foreground)" />
            <circle cx="20" cy="40" r="4" fill="var(--border)" /><circle cx="53" cy="40" r="4" fill="var(--chart-1)" />
            <circle cx="87" cy="40" r="4" fill="var(--border)" /><circle cx="120" cy="40" r="4" fill="var(--border)" />
          </svg>
          <p class="text-[var(--muted-foreground)]">Three edges per node from the left, center, and right neighbors in the previous layer.</p>
        </div>
        <div class="border border-[var(--border)] rounded-lg p-3 bg-[var(--background)] space-y-2">
          <div class="font-semibold text-[var(--foreground)]">all_to_all</div>
          <svg viewBox="0 0 140 52" class="w-full h-12" role="img" aria-label="all_to_all graph shape">
            <g stroke="var(--chart-1)" stroke-width="1.1" opacity="0.65">
              <line x1="20" y1="12" x2="20" y2="40" /><line x1="20" y1="12" x2="53" y2="40" /><line x1="20" y1="12" x2="87" y2="40" /><line x1="20" y1="12" x2="120" y2="40" />
              <line x1="53" y1="12" x2="20" y2="40" /><line x1="53" y1="12" x2="53" y2="40" /><line x1="53" y1="12" x2="87" y2="40" /><line x1="53" y1="12" x2="120" y2="40" />
              <line x1="87" y1="12" x2="20" y2="40" /><line x1="87" y1="12" x2="53" y2="40" /><line x1="87" y1="12" x2="87" y2="40" /><line x1="87" y1="12" x2="120" y2="40" />
              <line x1="120" y1="12" x2="20" y2="40" /><line x1="120" y1="12" x2="53" y2="40" /><line x1="120" y1="12" x2="87" y2="40" /><line x1="120" y1="12" x2="120" y2="40" />
            </g>
            <circle cx="20" cy="12" r="4" fill="var(--foreground)" /><circle cx="53" cy="12" r="4" fill="var(--foreground)" />
            <circle cx="87" cy="12" r="4" fill="var(--foreground)" /><circle cx="120" cy="12" r="4" fill="var(--foreground)" />
            <circle cx="20" cy="40" r="4" fill="var(--chart-1)" /><circle cx="53" cy="40" r="4" fill="var(--chart-1)" />
            <circle cx="87" cy="40" r="4" fill="var(--chart-1)" /><circle cx="120" cy="40" r="4" fill="var(--chart-1)" />
          </svg>
          <p class="text-[var(--muted-foreground)]">Every node in a layer waits for every node in the previous layer (barrier at each step).</p>
        </div>
        <div class="border border-[var(--border)] rounded-lg p-3 bg-[var(--background)] space-y-2">
          <div class="font-semibold text-[var(--foreground)]">random</div>
          <svg viewBox="0 0 140 52" class="w-full h-12" role="img" aria-label="random graph shape">
            <line x1="20" y1="12" x2="20" y2="40" stroke="var(--border)" stroke-width="1.25" />
            <line x1="53" y1="12" x2="53" y2="40" stroke="var(--border)" stroke-width="1.25" />
            <line x1="87" y1="12" x2="87" y2="40" stroke="var(--chart-1)" stroke-width="1.5" />
            <line x1="120" y1="12" x2="120" y2="40" stroke="var(--border)" stroke-width="1.25" />
            <line x1="20" y1="12" x2="87" y2="40" stroke="var(--chart-1)" stroke-width="1.5" />
            <line x1="53" y1="12" x2="120" y2="40" stroke="var(--border)" stroke-width="1.25" />
            <line x1="120" y1="12" x2="87" y2="40" stroke="var(--chart-1)" stroke-width="1.5" />
            <line x1="87" y1="12" x2="20" y2="40" stroke="var(--border)" stroke-width="1.25" />
            <circle cx="20" cy="12" r="4" fill="var(--foreground)" /><circle cx="53" cy="12" r="4" fill="var(--foreground)" />
            <circle cx="87" cy="12" r="4" fill="var(--foreground)" /><circle cx="120" cy="12" r="4" fill="var(--foreground)" />
            <circle cx="20" cy="40" r="4" fill="var(--border)" /><circle cx="53" cy="40" r="4" fill="var(--border)" />
            <circle cx="87" cy="40" r="4" fill="var(--chart-1)" /><circle cx="120" cy="40" r="4" fill="var(--border)" />
          </svg>
          <p class="text-[var(--muted-foreground)]">One column edge plus a mean of three random edges from the previous layer.</p>
        </div>
      </div>
    </section>

    <!-- Charts Grid 2: Dependency Task Graphs + Wide Task Graph -->
    <div class="grid grid-cols-1 lg:grid-cols-2 gap-4">

      <section class="bg-[var(--card)] border border-[var(--border)] rounded-xl p-5 space-y-3">
        <div class="flex flex-wrap items-start justify-between gap-2">
          <div>
            <h2 class="text-base font-semibold text-[var(--foreground)]">Dependency task-graph traversal</h2>
            <p id="graph-desc" class="text-xs text-[var(--muted-foreground)]"></p>
          </div>
          <div class="flex flex-wrap items-center gap-2">
            <div id="graph-threads-wrap" class="inline-flex rounded-md border border-[var(--border)] bg-[var(--background)] p-0.5 text-xs"></div>
            <div class="inline-flex rounded-md border border-[var(--border)] bg-[var(--background)] p-0.5 text-xs">
              <button id="graph-log" type="button" class="px-2 py-1 rounded font-medium">Log10</button>
              <button id="graph-lin" type="button" class="px-2 py-1 rounded font-medium">Linear</button>
            </div>
          </div>
        </div>
        <div id="graph-legend" class="flex flex-wrap gap-x-4 gap-y-1 text-xs"></div>
        <div id="graph-chart" class="w-full overflow-x-auto"></div>
        <p id="graph-footnote" class="text-xs text-[var(--muted-foreground)] border-t border-[var(--border)] pt-2.5"></p>
      </section>

      <section class="bg-[var(--card)] border border-[var(--border)] rounded-xl p-5 space-y-3">
        <div class="flex flex-wrap items-start justify-between gap-2">
          <div>
            <h2 class="text-base font-semibold text-[var(--foreground)]">Wide task graph (all four shapes)</h2>
            <p id="wide-desc" class="text-xs text-[var(--muted-foreground)]"></p>
          </div>
          <div class="flex flex-wrap items-center gap-2">
            <div id="wide-threads-wrap" class="inline-flex rounded-md border border-[var(--border)] bg-[var(--background)] p-0.5 text-xs"></div>
            <div class="inline-flex rounded-md border border-[var(--border)] bg-[var(--background)] p-0.5 text-xs">
              <button id="wide-log" type="button" class="px-2 py-1 rounded font-medium">Log10</button>
              <button id="wide-lin" type="button" class="px-2 py-1 rounded font-medium">Linear</button>
            </div>
          </div>
        </div>
        <div id="wide-legend" class="flex flex-wrap gap-x-4 gap-y-1 text-xs"></div>
        <div id="wide-chart" class="w-full overflow-x-auto"></div>
        <p id="wide-footnote" class="text-xs text-[var(--muted-foreground)] border-t border-[var(--border)] pt-2.5"></p>
      </section>

    </div>

    <!-- Fork / Join Shapes Legend -->
    <section class="bg-[var(--card)] border border-[var(--border)] rounded-xl p-5 space-y-3">
      <div class="flex flex-wrap items-baseline justify-between gap-2">
        <h2 class="text-base font-semibold text-[var(--foreground)]">Fork / Join shapes</h2>
        <span class="text-xs text-[var(--muted-foreground)]">One shared tree of 4096 nodes per thread that forks from root and joins back</span>
      </div>
      <div class="grid grid-cols-1 sm:grid-cols-2 gap-3 text-xs">
        <div class="border border-[var(--border)] rounded-lg p-3 bg-[var(--background)] space-y-2">
          <div class="flex items-center justify-between gap-2">
            <span class="font-semibold text-[var(--foreground)]">balanced (b=2, b=8)</span>
            <span class="text-xs text-[var(--muted-foreground)]">topology_cv ~ 0</span>
          </div>
          <svg viewBox="0 0 240 56" class="w-full h-14" role="img" aria-label="balanced fork join tree">
            <g stroke="var(--chart-1)" stroke-width="1.5">
              <line x1="120" y1="8" x2="70" y2="26" /><line x1="120" y1="8" x2="170" y2="26" />
              <line x1="70" y1="26" x2="45" y2="46" /><line x1="70" y1="26" x2="95" y2="46" />
              <line x1="170" y1="26" x2="145" y2="46" /><line x1="170" y1="26" x2="195" y2="46" />
            </g>
            <circle cx="120" cy="8" r="4" fill="var(--foreground)" />
            <circle cx="70" cy="26" r="3.5" fill="var(--chart-1)" /><circle cx="170" cy="26" r="3.5" fill="var(--chart-1)" />
            <circle cx="45" cy="46" r="3.5" fill="var(--chart-1)" /><circle cx="95" cy="46" r="3.5" fill="var(--chart-1)" />
            <circle cx="145" cy="46" r="3.5" fill="var(--chart-1)" /><circle cx="195" cy="46" r="3.5" fill="var(--chart-1)" />
          </svg>
          <p class="text-[var(--muted-foreground)]">Every internal node spawns 2 children (deep tree) or 8 children (shallow tree) with even branch sizes.</p>
        </div>
        <div class="border border-[var(--border)] rounded-lg p-3 bg-[var(--background)] space-y-2">
          <div class="flex items-center justify-between gap-2">
            <span class="font-semibold text-[var(--foreground)]">unbalanced (b=2, b=8)</span>
            <span class="text-xs text-[var(--muted-foreground)]">topology_cv = 3.87</span>
          </div>
          <svg viewBox="0 0 240 56" class="w-full h-14" role="img" aria-label="unbalanced fork join tree">
            <g stroke="var(--border)" stroke-width="1.3">
              <line x1="120" y1="8" x2="36" y2="24" /><line x1="120" y1="8" x2="72" y2="24" />
              <line x1="120" y1="8" x2="108" y2="24" /><line x1="120" y1="8" x2="144" y2="24" />
            </g>
            <g stroke="var(--chart-1)" stroke-width="1.6">
              <line x1="120" y1="8" x2="188" y2="22" /><line x1="188" y1="22" x2="168" y2="36" />
              <line x1="188" y1="22" x2="208" y2="36" /><line x1="168" y1="36" x2="156" y2="48" />
              <line x1="168" y1="36" x2="180" y2="48" /><line x1="208" y1="36" x2="196" y2="48" />
              <line x1="208" y1="36" x2="220" y2="48" />
            </g>
            <circle cx="120" cy="8" r="4" fill="var(--foreground)" />
            <circle cx="36" cy="24" r="3" fill="var(--border)" /><circle cx="72" cy="24" r="3" fill="var(--border)" />
            <circle cx="108" cy="24" r="3" fill="var(--border)" /><circle cx="144" cy="24" r="3" fill="var(--border)" />
            <circle cx="188" cy="22" r="3.5" fill="var(--chart-1)" />
            <circle cx="168" cy="36" r="3.5" fill="var(--chart-1)" /><circle cx="208" cy="36" r="3.5" fill="var(--chart-1)" />
            <circle cx="156" cy="48" r="3" fill="var(--chart-1)" /><circle cx="180" cy="48" r="3" fill="var(--chart-1)" />
            <circle cx="196" cy="48" r="3" fill="var(--chart-1)" /><circle cx="220" cy="48" r="3" fill="var(--chart-1)" />
          </svg>
          <p class="text-[var(--muted-foreground)]">Sixteen root branches where one deep branch holds nearly the whole tree while fifteen finish early.</p>
        </div>
      </div>
    </section>

    <!-- Chart 6: Fork / Join -->
    <section class="bg-[var(--card)] border border-[var(--border)] rounded-xl p-5 space-y-3">
      <div class="flex flex-wrap items-start justify-between gap-2">
        <div>
          <h2 class="text-base font-semibold text-[var(--foreground)]">Fork / Join traversal</h2>
          <p id="fork-desc" class="text-xs text-[var(--muted-foreground)]"></p>
        </div>
        <div class="flex flex-wrap items-center gap-2">
          <div id="fork-threads-wrap" class="inline-flex rounded-md border border-[var(--border)] bg-[var(--background)] p-0.5 text-xs"></div>
          <div class="inline-flex rounded-md border border-[var(--border)] bg-[var(--background)] p-0.5 text-xs">
            <button id="fork-log" type="button" class="px-2 py-1 rounded font-medium">Log10</button>
            <button id="fork-lin" type="button" class="px-2 py-1 rounded font-medium">Linear</button>
          </div>
        </div>
      </div>
      <div id="fork-legend" class="flex flex-wrap gap-x-4 gap-y-1 text-xs"></div>
      <div id="fork-chart" class="w-full overflow-x-auto"></div>
      <p id="fork-footnote" class="text-xs text-[var(--muted-foreground)] border-t border-[var(--border)] pt-2.5"></p>
    </section>

    <!-- Core Design Principles -->
    <section class="bg-[var(--card)] border border-[var(--border)] rounded-xl p-5 space-y-3">
      <h2 class="text-base font-semibold text-[var(--foreground)]">Core design</h2>
      <div class="grid grid-cols-1 sm:grid-cols-2 lg:grid-cols-4 gap-3 text-xs">
        <div class="border border-[var(--border)] rounded-lg p-3.5 space-y-1 bg-[var(--background)]">
          <div class="font-semibold text-[var(--foreground)]">1 to 15 priorities</div>
          <p class="text-[var(--muted-foreground)]">The caller picks the priority count at compile time. Strict priority order holds across the whole tree.</p>
        </div>
        <div class="border border-[var(--border)] rounded-lg p-3.5 space-y-1 bg-[var(--background)]">
          <div class="font-semibold text-[var(--foreground)]">Zero core allocation</div>
          <p class="text-[var(--muted-foreground)]">The lockfree tree owns no threads, no mutexes, and no heap memory. The caller places every item.</p>
        </div>
        <div class="border border-[var(--border)] rounded-lg p-3.5 space-y-1 bg-[var(--background)]">
          <div class="font-semibold text-[var(--foreground)]">Cross-platform</div>
          <p class="text-[var(--muted-foreground)]">Runs on desktop and mobile targets with identical user-space schedule behavior across OS platforms.</p>
        </div>
        <div class="border border-[var(--border)] rounded-lg p-3.5 space-y-1 bg-[var(--background)]">
          <div class="font-semibold text-[var(--foreground)]">NUMA aware</div>
          <p class="text-[var(--muted-foreground)]">The caller controls work placement and locality policy without changes to the core lockfree tree.</p>
        </div>
      </div>
    </section>

  </div>

  <script>
    const DATA = __SHOWCASE_DATA__;
    const MACHINE_KEYS = Object.keys(DATA);
    const STATE = {
      machine: MACHINE_KEYS[0],
      steadyScale: "lin",
      handoffScale: "lin",
      overScale: "log",
      graphScale: "log",
      wideScale: "log",
      forkScale: "log",
      graphThread: "",
      wideThread: "",
      forkThread: ""
    };

    function fmtNum(v) {
      if (v >= 10000) return Math.round(v).toLocaleString("en-US");
      if (v >= 100) return v.toFixed(0);
      if (v >= 10) return v.toFixed(1);
      if (v >= 1) return v.toFixed(2);
      return v.toFixed(3);
    }

    function formatOps(v) {
      if (v === 0) return "0";
      if (v >= 1e9) return Number((v / 1e9).toFixed(2)) + "B";
      if (v >= 1e6) return Number((v / 1e6).toFixed(1)) + "M";
      if (v >= 1e3) return Number((v / 1e3).toFixed(0)) + "K";
      return Math.round(v).toString();
    }

    function formatTick(t) {
      if (t === 0) return "0";
      if (t >= 1000) return Number((t / 1000).toFixed(1)) + "k";
      if (t >= 1) return Math.round(t).toString();
      return Number(t.toPrecision(2)).toString();
    }

    function renderLegend(elId, series) {
      document.getElementById(elId).innerHTML = series.map((s) => `
        <span class="inline-flex items-center gap-1.5 text-[var(--muted-foreground)]">
          <span class="w-2.5 h-2.5 rounded-sm inline-block shrink-0" style="background-color:${s.color}"></span>
          <span>${s.name}</span>
        </span>
      `).join("");
    }

    function makeScale(values, mode) {
      const flat = values.filter((v) => v > 0);
      if (!flat.length) return { ticks: [0, 1], norm: () => 0 };
      if (mode === "log") {
        const minExp = Math.floor(Math.log10(Math.min(...flat)));
        const maxExp = Math.ceil(Math.log10(Math.max(...flat)));
        const ticks = [];
        for (let e = minExp; e <= maxExp; e++) ticks.push(Math.pow(10, e));
        return { ticks, norm: (v) => v > 0 ? (Math.log10(v) - minExp) / (maxExp - minExp || 1) : 0 };
      }
      const rawMax = Math.max(...flat) * 1.1;
      const rawStep = rawMax / 4;
      const mag = Math.pow(10, Math.floor(Math.log10(rawStep || 1)));
      const normStep = rawStep / mag;
      const niceNorm = normStep <= 1 ? 1 : normStep <= 2 ? 2 : normStep <= 5 ? 5 : 10;
      const step = niceNorm * mag;
      const maxVal = step * 4;
      return { ticks: [0, step, step * 2, step * 3, maxVal], norm: (v) => v / (maxVal || 1) };
    }

    function renderLineChart(elId, cfg, scaleMode) {
      const W = 460, H = 220;
      const pad = { l: 52, r: 16, t: 12, b: 32 };
      const cw = W - pad.l - pad.r;
      const ch = H - pad.t - pad.b;
      const allVals = cfg.series.flatMap((s) => s.values);
      const sc = makeScale(allVals, scaleMode);
      const n = cfg.xLabels.length;
      const xAt = (i) => pad.l + (n === 1 ? cw / 2 : (i / (n - 1)) * cw);
      const yAt = (v) => pad.t + ch - sc.norm(v) * ch;

      let grid = "";
      sc.ticks.forEach((t) => {
        const y = yAt(t);
        grid += `<line x1="${pad.l}" y1="${y}" x2="${W - pad.r}" y2="${y}" stroke="var(--border)" stroke-dasharray="3 3" />`;
        grid += `<text x="${pad.l - 6}" y="${y + 4}" text-anchor="end" font-size="12" fill="var(--muted-foreground)">${formatOps(t)}</text>`;
      });

      let xTicks = "";
      cfg.xLabels.forEach((lbl, i) => {
        xTicks += `<text x="${xAt(i)}" y="${H - 8}" text-anchor="middle" font-size="12" fill="var(--muted-foreground)">${lbl}</text>`;
      });

      let lines = "";
      cfg.series.forEach((s) => {
        const pts = s.values.map((v, i) => `${xAt(i).toFixed(1)},${yAt(v).toFixed(1)}`).join(" ");
        lines += `<polyline fill="none" stroke="${s.color}" stroke-width="2.5" stroke-linejoin="round" stroke-linecap="round" points="${pts}" />`;
        s.values.forEach((v, i) => {
          lines += `<circle cx="${xAt(i).toFixed(1)}" cy="${yAt(v).toFixed(1)}" r="3.5" fill="${s.color}"><title>${s.name} (${cfg.xLabels[i]}): ${formatOps(v)} ops/s</title></circle>`;
        });
      });

      document.getElementById(elId).innerHTML = `<svg viewBox="0 0 ${W} ${H}" class="w-full min-w-[320px] h-auto" role="img">${grid}${xTicks}${lines}</svg>`;
    }

    function renderGroupedBarChart(elId, categories, series, scaleMode) {
      const W = 520, H = 225;
      const pad = { l: 56, r: 14, t: 12, b: 32 };
      const cw = W - pad.l - pad.r;
      const ch = H - pad.t - pad.b;
      const allVals = series.flatMap((s) => s.values);
      const sc = makeScale(allVals, scaleMode);
      const yAt = (v) => pad.t + ch - sc.norm(v) * ch;

      let grid = "";
      sc.ticks.forEach((t) => {
        const y = yAt(t);
        grid += `<line x1="${pad.l}" y1="${y}" x2="${W - pad.r}" y2="${y}" stroke="var(--border)" stroke-dasharray="3 3" />`;
        grid += `<text x="${pad.l - 6}" y="${y + 4}" text-anchor="end" font-size="12" fill="var(--muted-foreground)">${formatTick(t)}</text>`;
      });

      const groupW = cw / categories.length;
      const innerPad = groupW * 0.16;
      const usableW = groupW - innerPad * 2;
      const barW = Math.max(8, (usableW - (series.length - 1) * 4) / series.length);

      let bars = "";
      categories.forEach((cat, gi) => {
        const gx = pad.l + gi * groupW + innerPad;
        const center = pad.l + (gi + 0.5) * groupW;
        bars += `<text x="${center}" y="${H - 8}" text-anchor="middle" font-size="12" fill="var(--muted-foreground)">${cat}</text>`;
        series.forEach((s, si) => {
          const val = s.values[gi];
          const y = yAt(val);
          const h = Math.max(2, pad.t + ch - y);
          const x = gx + si * (barW + 4);
          bars += `<rect x="${x.toFixed(1)}" y="${y.toFixed(1)}" width="${barW.toFixed(1)}" height="${h.toFixed(1)}" rx="3" fill="${s.color}"><title>${cat} -- ${s.name}: ${fmtNum(val)}</title></rect>`;
        });
      });

      document.getElementById(elId).innerHTML = `<svg viewBox="0 0 ${W} ${H}" class="w-full min-w-[340px] h-auto" role="img">${grid}${bars}</svg>`;
    }

    function setToggle(idA, idB, activeA) {
      const a = "px-2 py-1 rounded font-medium bg-[var(--primary)] text-[var(--primary-foreground)]";
      const b = "px-2 py-1 rounded font-medium text-[var(--muted-foreground)]";
      document.getElementById(idA).className = activeA ? a : b;
      document.getElementById(idB).className = !activeA ? a : b;
    }

    function renderThreadButtons(wrapId, mapObj, stateKey) {
      const keys = Object.keys(mapObj);
      const wrap = document.getElementById(wrapId);
      if (!keys.length) { wrap.style.display = "none"; return null; }
      if (!keys.includes(STATE[stateKey])) STATE[stateKey] = keys[0];
      wrap.style.display = keys.length > 1 ? "inline-flex" : "none";
      wrap.innerHTML = keys.map((k) => {
        const active = STATE[stateKey] === k;
        const cls = active
          ? "px-2 py-1 rounded font-medium bg-[var(--primary)] text-[var(--primary-foreground)]"
          : "px-2 py-1 rounded font-medium text-[var(--muted-foreground)]";
        return `<button type="button" data-key="${k}" class="${cls}">${k.slice(1)}T</button>`;
      }).join("");
      wrap.querySelectorAll("button").forEach((btn) => {
        btn.addEventListener("click", () => { STATE[stateKey] = btn.dataset.key; renderAll(); });
      });
      return mapObj[STATE[stateKey]];
    }

    function renderAll() {
      const m = DATA[STATE.machine];
      const mb = document.getElementById("machine-buttons");
      mb.innerHTML = MACHINE_KEYS.map((k) => {
        const active = k === STATE.machine;
        const cls = active
          ? "px-3 py-1.5 rounded-md font-medium transition-colors bg-[var(--primary)] text-[var(--primary-foreground)]"
          : "px-3 py-1.5 rounded-md font-medium transition-colors text-[var(--muted-foreground)] hover:text-[var(--foreground)]";
        return `<button type="button" data-machine="${k}" class="${cls}">${DATA[k].label}</button>`;
      }).join("");
      mb.querySelectorAll("button").forEach((btn) => {
        btn.addEventListener("click", () => { STATE.machine = btn.dataset.machine; renderAll(); });
      });

      document.getElementById("machine-note").textContent = m.note;
      document.getElementById("kpi-scale").textContent = m.kpiScale;
      document.getElementById("kpi-scale-sub").textContent = m.kpiScaleSub;
      document.getElementById("kpi-occ").textContent = m.kpiOcc;
      document.getElementById("kpi-over").textContent = m.kpiOver;
      document.getElementById("kpi-over-sub").textContent = m.kpiOverSub;

      setToggle("steady-lin", "steady-log", STATE.steadyScale === "lin");
      renderLegend("steady-legend", m.steady.series);
      renderLineChart("steady-chart", m.steady, STATE.steadyScale);
      document.getElementById("steady-footnote").textContent = m.steady.footnote;

      setToggle("handoff-lin", "handoff-log", STATE.handoffScale === "lin");
      renderLegend("handoff-legend", m.handoff.series);
      renderLineChart("handoff-chart", m.handoff, STATE.handoffScale);
      document.getElementById("handoff-footnote").textContent = m.handoff.footnote;

      setToggle("over-log", "over-lin", STATE.overScale === "log");
      renderLegend("over-legend", m.over.series);
      renderGroupedBarChart("over-chart", m.over.xLabels, m.over.series, STATE.overScale);
      document.getElementById("over-footnote").textContent = m.over.footnote;

      setToggle("graph-log", "graph-lin", STATE.graphScale === "log");
      const gCfg = renderThreadButtons("graph-threads-wrap", m.graph, "graphThread");
      if (gCfg) {
        document.getElementById("graph-desc").textContent = gCfg.desc;
        renderLegend("graph-legend", gCfg.series);
        renderGroupedBarChart("graph-chart", gCfg.shapes, gCfg.series, STATE.graphScale);
        document.getElementById("graph-footnote").textContent = gCfg.footnote;
      }

      setToggle("wide-log", "wide-lin", STATE.wideScale === "log");
      const wCfg = renderThreadButtons("wide-threads-wrap", m.wide, "wideThread");
      if (wCfg) {
        document.getElementById("wide-desc").textContent = wCfg.desc;
        renderLegend("wide-legend", wCfg.series);
        renderGroupedBarChart("wide-chart", wCfg.categories, wCfg.series, STATE.wideScale);
        document.getElementById("wide-footnote").textContent = wCfg.footnote;
      }

      setToggle("fork-log", "fork-lin", STATE.forkScale === "log");
      const fCfg = renderThreadButtons("fork-threads-wrap", m.fork, "forkThread");
      if (fCfg) {
        document.getElementById("fork-desc").textContent = fCfg.desc;
        renderLegend("fork-legend", fCfg.series);
        renderGroupedBarChart("fork-chart", fCfg.shapes, fCfg.series, STATE.forkScale);
        document.getElementById("fork-footnote").textContent = fCfg.footnote;
      }
    }

    document.getElementById("steady-lin").addEventListener("click", () => { STATE.steadyScale = "lin"; renderAll(); });
    document.getElementById("steady-log").addEventListener("click", () => { STATE.steadyScale = "log"; renderAll(); });
    document.getElementById("handoff-lin").addEventListener("click", () => { STATE.handoffScale = "lin"; renderAll(); });
    document.getElementById("handoff-log").addEventListener("click", () => { STATE.handoffScale = "log"; renderAll(); });
    document.getElementById("over-log").addEventListener("click", () => { STATE.overScale = "log"; renderAll(); });
    document.getElementById("over-lin").addEventListener("click", () => { STATE.overScale = "lin"; renderAll(); });
    document.getElementById("graph-log").addEventListener("click", () => { STATE.graphScale = "log"; renderAll(); });
    document.getElementById("graph-lin").addEventListener("click", () => { STATE.graphScale = "lin"; renderAll(); });
    document.getElementById("wide-log").addEventListener("click", () => { STATE.wideScale = "log"; renderAll(); });
    document.getElementById("wide-lin").addEventListener("click", () => { STATE.wideScale = "lin"; renderAll(); });
    document.getElementById("fork-log").addEventListener("click", () => { STATE.forkScale = "log"; renderAll(); });
    document.getElementById("fork-lin").addEventListener("click", () => { STATE.forkScale = "lin"; renderAll(); });

    renderAll();
  </script>
</body>
</html>
"""


def fmt_ops(v):
    if v >= 1e9:
        return f"{v / 1e9:.2f}B"
    if v >= 1e6:
        return f"{v / 1e6:.1f}M"
    if v >= 1e3:
        return f"{v / 1e3:.0f}K"
    return f"{v:.0f}"


def slugify(text):
    return re.sub(r"[^a-z0-9]+", "_", text.lower()).strip("_")


def unwrap_series(series):
    for s in series:
        s["values"] = [v[0] if isinstance(v, list) else v for v in s["values"]]


def build_machine_entry(manifest):
    steady = manifest["steady"]
    unwrap_series(steady["series"])
    j_steady = steady["series"][0]["values"]
    q_steady = steady["series"][1]["values"]
    threads = steady.get("threads", [])
    max_t = threads[-1] if threads else "?"
    scale_x = (j_steady[-1] / j_steady[0]) if j_steady and j_steady[0] > 0 else 0.0
    lead_x = (j_steady[-1] / q_steady[-1]) if j_steady and q_steady and q_steady[-1] > 0 else 0.0
    steady["footnote"] = (
        f"Joblet reaches {fmt_ops(j_steady[-1])} ops/sec at {max_t}T "
        f"({scale_x:.1f}x scale) against {fmt_ops(q_steady[-1])} for TBB queue per thread."
        if j_steady and q_steady
        else ""
    )

    handoff = manifest["handoff"]
    unwrap_series(handoff["series"])
    j_hand = handoff["series"][0]["values"]
    q_hand = handoff["series"][1]["values"]
    c_lbls = handoff.get("xLabels", [])
    handoff["footnote"] = (
        f"At {c_lbls[-1]} consumers, Joblet holds {fmt_ops(j_hand[-1])} ops/sec "
        f"against {fmt_ops(q_hand[-1])} for TBB queue per thread."
        if j_hand and q_hand and c_lbls
        else ""
    )

    over = manifest["oversubscription"]
    unwrap_series(over["series"])
    j_over = over["series"][0]["values"]
    q_over = over["series"][1]["values"]
    over["footnote"] = (
        f"At maximum sharing ({over['xLabels'][-1]}), Joblet reads {j_over[-1]:.2f} ns/op "
        f"against {q_over[-1]:.1f} ns/op for TBB queue per thread."
        if j_over and q_over
        else ""
    )

    for grp in (manifest["task_graph"], manifest["wide_graph"], manifest["fork_join"]):
        for _, cfg in grp.items():
            unwrap_series(cfg["series"])
            cfg["footnote"] = ""

    occ = manifest.get("occupancy_pct")
    return {
        "label": manifest.get("label") or manifest.get("machine", "Machine"),
        "note": f"Measured {manifest.get('date', 'unknown')} | ISA: {manifest.get('isa', 'n/a')} | commit {manifest.get('git_commit', 'unknown')}",
        "kpiScale": f"{scale_x:.1f}x",
        "kpiScaleSub": f"{lead_x:.2f}x vs queue per thread at {max_t}T",
        "kpiOcc": f"<= {occ}%" if occ is not None else "n/a",
        "kpiOver": f"{j_over[-1]:.2f} ns" if j_over else "n/a",
        "kpiOverSub": f"queue per thread: {q_over[-1]:.1f} ns" if q_over else "",
        "steady": steady,
        "handoff": handoff,
        "over": over,
        "graph": manifest["task_graph"],
        "wide": manifest["wide_graph"],
        "fork": manifest["fork_join"],
    }


def main():
    parser = argparse.ArgumentParser(description="Build the HTML showcase from a folder of machine .zip files.")
    parser.add_argument("zips_dir", help="Folder containing one .zip archive per machine")
    parser.add_argument("--out", default="showcase.html", help="Output HTML path (default: showcase.html)")
    args = parser.parse_args()

    zip_paths = sorted(glob.glob(os.path.join(args.zips_dir, "*.zip")))
    if not zip_paths:
        raise SystemExit(f"No .zip files found in {args.zips_dir}")

    data = {}
    for zp in zip_paths:
        with zipfile.ZipFile(zp, "r") as zf:
            if "manifest.json" not in zf.namelist():
                raise SystemExit(f"{zp} does not contain manifest.json")
            manifest = json.loads(zf.read("manifest.json").decode("utf-8"))
        key = slugify(os.path.splitext(os.path.basename(zp))[0])
        while key in data:
            key += "_"
        data[key] = build_machine_entry(manifest)

    html = HTML_TEMPLATE.replace("__SHOWCASE_DATA__", json.dumps(data, indent=2))
    out_dir = os.path.dirname(os.path.abspath(args.out))
    if out_dir:
        os.makedirs(out_dir, exist_ok=True)
    with open(args.out, "w", encoding="utf-8") as f:
        f.write(html)
    print(f"[showcase_html] Wrote {args.out} ({len(data)} machine(s): {', '.join(data.keys())})")


if __name__ == "__main__":
    main()
