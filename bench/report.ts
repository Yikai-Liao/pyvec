// SPDX-License-Identifier: MIT

import { readFile, writeFile } from "node:fs/promises";
import { join } from "node:path";
import { baselineCaseId, caseName, IMPLEMENTATIONS, workloadEntry } from "./catalog.ts";
import {
  type BaselineRun,
  type ComparisonSummary,
  formatBytes,
  formatNs,
  formatRatio,
  hasMemoryImprovement,
  hasMemoryRegression,
  type LocalRun,
  type LocalSummary,
  median,
  summarizeComparison,
  summarizeLocal,
} from "./model.ts";
import { formatChange } from "./plot/annotations.ts";
import { renderChanges } from "./plot/changes.ts";
import { type PlotRow, type RowChart, renderRows, type Swatch } from "./plot/rows.ts";

const RATIO_LIMIT = 32;

const baselineLegend: [Swatch[], string][] = [
  [["primary"], "PyVec primary"],
  [["alternate"], "PyVec paged"],
  [["secondary"], "PyVec indirect"],
  [["comparison"], "STL baseline"],
];

function speedScale(ratios: number[], referenceLabel: string): RowChart["scale"] {
  const reach = Math.max(2, ...ratios.map((r) => Math.min(RATIO_LIMIT, Math.max(r, 1 / r)) * 1.08));
  const span = Math.min(RATIO_LIMIT, 2 ** Math.ceil(Math.log2(reach)));
  const steps = Math.log2(span);
  const every = steps <= 3 && referenceLabel.length <= 14 ? 1 : 2;
  const ticks = [{ value: 1, label: referenceLabel }];
  for (let k = every; k <= steps; k += every) {
    ticks.push({ value: 2 ** k, label: `${2 ** k}×` }, { value: 2 ** -k, label: `1/${2 ** k}×` });
  }
  return { low: 1 / span, high: span, ticks, origin: 1, clamp: true };
}

/** Shared paired time-change SVG for local and PR reports. */
export function renderTimeChangesSvg(summary: ComparisonSummary, baseLabel: string): string {
  const counts =
    [
      ...(summary.slower.length ? [`${summary.slower.length} slower`] : []),
      ...(summary.faster.length ? [`${summary.faster.length} faster`] : []),
    ].join(" · ") || "no alerts";
  return renderChanges({
    title: {
      input: `Run time against ${baseLabel}`,
      sub: "paired AB/BA Google Benchmark samples",
      tag: "",
      strong: true,
    },
    headline: `Benchmark time changes against ${baseLabel}: pyvec ${counts}`,
    description: summary.rows
      .map((s) => `${s.id}: ${formatChange(s.ratio - 1)} (${s.verdict})`)
      .join("; "),
    columns: [
      {
        name: "pyvec",
        value: formatChange(summary.timeGeomean - 1),
        detail: counts,
        tone: summary.timeGeomean < 1 ? "primary" : summary.timeGeomean > 1 ? "secondary" : "text",
      },
    ],
    groups: summary.bySection.map(([title, rows]) => ({
      title,
      rows: rows.map((s) => ({
        name: { ...caseName(s.id), strong: Math.abs(s.ratio - 1) >= 0.2 },
        cells: [
          {
            change: s.ratio - 1,
            value: formatChange(s.ratio - 1),
            status:
              s.verdict === "slower" ? "slower" : s.verdict === "faster" ? "faster" : "within",
            major: Math.abs(s.ratio - 1) >= 0.2,
          },
        ],
      })),
    })),
    majorLabel: "20% or more",
  });
}

/** Shared deterministic heap-memory change SVG for local and PR reports. */
export function renderMemoryChangesSvg(summary: ComparisonSummary, baseLabel: string): string {
  const peakHigher = summary.rows.filter((s) => s.memory.peakVerdict === "higher").length;
  const retainedHigher = summary.rows.filter((s) => s.memory.retainedVerdict === "higher").length;
  return renderChanges({
    title: {
      input: `Heap memory against ${baseLabel}`,
      sub: "epoch-scoped operator new/delete counters",
      tag: "",
      strong: true,
    },
    headline: `Heap memory changes against ${baseLabel}: ${summary.memHigher.length} higher, ${summary.memLower.length} lower`,
    description: summary.rows
      .map(
        (s) =>
          `${s.id}: peak ${formatBytes(s.memory.currentPeakBytes)}, retained ${formatBytes(s.memory.currentRetainedBytes)}, allocs ${s.memory.currentAllocCount}`,
      )
      .join("; "),
    columns: [
      {
        name: "Peak heap",
        value: formatChange(summary.peakGeomean - 1),
        detail: peakHigher ? `${peakHigher} higher` : "no alerts",
        tone:
          summary.peakGeomean < 0.99
            ? "primary"
            : summary.peakGeomean > 1.01
              ? "secondary"
              : "text",
      },
      {
        name: "Retained heap",
        value: formatChange(summary.retainedGeomean - 1),
        detail: retainedHigher ? `${retainedHigher} higher` : "no alerts",
        tone:
          summary.retainedGeomean < 0.99
            ? "primary"
            : summary.retainedGeomean > 1.01
              ? "secondary"
              : "text",
      },
    ],
    groups: summary.bySection.map(([title, rows]) => ({
      title,
      rows: rows.map((s) => {
        const peakChange = s.memory.peakRatio === null ? null : s.memory.peakRatio - 1;
        const retChange = s.memory.retainedRatio === null ? null : s.memory.retainedRatio - 1;
        return {
          name: { ...caseName(s.id), strong: hasMemoryRegression(s) },
          cells: [
            {
              change: peakChange,
              value: formatChange(peakChange),
              status:
                s.memory.peakVerdict === "higher"
                  ? "slower"
                  : s.memory.peakVerdict === "lower"
                    ? "faster"
                    : "within",
              major: Math.abs(peakChange ?? 0) >= 0.1,
            },
            {
              change: retChange,
              value: formatChange(retChange),
              status:
                s.memory.retainedVerdict === "higher"
                  ? "slower"
                  : s.memory.retainedVerdict === "lower"
                    ? "faster"
                    : "within",
              major: Math.abs(retChange ?? 0) >= 0.1,
            },
          ],
        };
      }),
    })),
    majorLabel: "10% or more",
    axis: ["← less memory", "more memory →"],
  });
}

/** Shared one-line same-host `std::vector<Note>` anchor summary. */
export function renderAnchorLine(summary: ComparisonSummary): string | null {
  if (!summary.anchors.length) return null;
  const rel = summary.relativeToStdVector
    .map(({ label, speed }) => `${label} **${formatRatio(speed)}**`)
    .join(" · ");
  const drift = summary.anchors
    .map((a) => `\`${a.id.split("/")[1]}\` ${formatChange(a.ratio - 1)}`)
    .join(", ");
  return rel
    ? `**vs \`std::vector<Note>\` (1×, same host)**: ${rel} *(anchor A/B: ${drift})*`
    : `**\`std::vector<Note>\` anchor A/B**: ${drift}`;
}

/** Shared Markdown detail table for local and PR reports. */
export function renderComparisonTable(rows: LocalSummary[]): string {
  return [
    "| Case | Time (base → curr) | Ratio | 99% interval | Peak heap | Retained heap | Allocs (Δ) | Verdict |",
    "|---|---|---:|---:|---:|---:|---:|---|",
    ...rows.map((s) => {
      const m = s.memory;
      const allocStr =
        m.allocDelta === 0
          ? `${m.currentAllocCount}`
          : `${m.currentAllocCount} (${m.allocDelta > 0 ? "+" : ""}${m.allocDelta})`;
      const memFlag = hasMemoryRegression(s) ? " · mem↑" : hasMemoryImprovement(s) ? " · mem↓" : "";
      return `| \`${s.id}\` | ${formatNs(s.baselineMedianNs)} → ${formatNs(s.currentMedianNs)} | ${s.ratio.toFixed(4)}× | ${s.low.toFixed(3)}–${s.high.toFixed(3)} | ${formatBytes(m.currentPeakBytes)} (${formatChange(m.peakRatio === null ? null : m.peakRatio - 1)}) | ${formatBytes(m.currentRetainedBytes)} (${formatChange(m.retainedRatio === null ? null : m.retainedRatio - 1)}) | ${allocStr} | ${s.verdict}${memFlag} |`;
    }),
  ].join("\n");
}

/** Write local revision comparison SVGs, Markdown, and JSON summary. */
export async function renderLocalReport(directory: string, input?: LocalRun) {
  const run =
    input ?? (JSON.parse(await readFile(join(directory, "local.json"), "utf8")) as LocalRun);
  if (run.schema !== 1) throw new Error("Unsupported local result schema");

  const summary = summarizeComparison(summarizeLocal(run));
  const ratios = summary.rows.flatMap((s) => [s.low, s.high]);
  const reach = 2 ** Math.ceil(Math.log2(Math.max(1.5, ...ratios.map((v) => Math.max(v, 1 / v)))));
  const ticks = [];
  for (let k = -Math.log2(reach); k <= Math.log2(reach); k++) {
    ticks.push({ value: 2 ** k, label: `${2 ** k}×` });
  }

  const localSvg = renderRows({
    title: "Working tree against baseline commit",
    guide: "Adjacent AB/BA Google Benchmark ratios · lower is faster · 99% median interval",
    columns: ["Ratio", "99% interval", "Retained", "Allocs"],
    groups: summary.bySection.map(([title, rows]) => ({
      title,
      rows: rows.map((s) => ({
        name: caseName(s.id),
        marks: [
          {
            value: s.ratio,
            tone:
              s.verdict === "slower"
                ? "secondary"
                : s.verdict === "faster"
                  ? "primary"
                  : "comparison",
          },
        ],
        span: [s.low, s.high],
        cells: [
          `${s.ratio.toFixed(4)}×`,
          `${s.low.toFixed(3)}–${s.high.toFixed(3)}`,
          formatBytes(s.memory.currentRetainedBytes),
          s.memory.currentAllocCount.toLocaleString("en-US"),
        ],
        strong: s.verdict !== "within noise",
        lead: s.verdict === "faster",
      })),
    })),
    scale: { low: 1 / reach, high: reach, ticks, origin: 1, clamp: false },
    legend: [
      [["primary"], "faster (>5%)"],
      [["secondary"], "slower (>5%)"],
      [["comparison"], "within noise"],
    ],
    axis: ["← less time", "more time →"],
  });

  const baseLabel = run.baseline.slice(0, 7);
  const anchorLine = renderAnchorLine(summary);
  const markdown = `# Local revision comparison

Baseline: \`${run.baseline}\` · Current HEAD: \`${run.head}\` (${run.dirty ? "dirty working tree" : "clean"}).

- **Timing**: adjacent AB/BA Google Benchmark samples (ASLR \`${run.host.aslr}\`, CPU \`${run.host.affinity}\`). Alerts require the entire 99% median interval outside \`0.95–1.05\`.
- **Memory**: deterministic epoch-scoped \`pyvec_bench_mem\` counters. Alerts fire on > 2% and > 4 KiB (or > 4 allocations).
${anchorLine ? `\n${anchorLine}\n` : ""}
![Working tree against baseline](local.svg)

![Time change overview](changes.svg)

![Heap memory change overview](memory.svg)

${renderComparisonTable(summary.rows)}
`;

  await Promise.all([
    writeFile(join(directory, "local.svg"), localSvg),
    writeFile(join(directory, "changes.svg"), renderTimeChangesSvg(summary, baseLabel)),
    writeFile(join(directory, "memory.svg"), renderMemoryChangesSvg(summary, baseLabel)),
    writeFile(join(directory, "index.md"), markdown),
    writeFile(join(directory, "summaries.json"), `${JSON.stringify(summary.rows, null, 2)}\n`),
  ]);

  return {
    kind: "revision-comparison",
    baseline: run.baseline,
    head: run.head,
    dirty: run.dirty,
    cases: summary.rows.length,
    geomeanRatio: Number(summary.timeGeomean.toFixed(4)),
    slower: summary.slower.length,
    faster: summary.faster.length,
    memoryHigher: summary.memHigher.length,
    memoryLower: summary.memLower.length,
  };
}

/** Write local container baseline SVGs (normalized speed + absolute memory) and Markdown. */
export async function renderBaselineReport(directory: string, input?: BaselineRun) {
  const run =
    input ?? (JSON.parse(await readFile(join(directory, "baselines.json"), "utf8")) as BaselineRun);
  if (run.schema !== 1 || run.kind !== "baselines")
    throw new Error("Unsupported baselines result schema");

  const sections: string[] = [];
  const memoryGroups: { title: string; rows: PlotRow[] }[] = [];
  const allMemValues: number[] = [];

  for (const workloadId of run.workloads) {
    const workload = workloadEntry(workloadId);
    const refId = baselineCaseId(workload.id, workload.reference, workload.n);
    const refSamples = run.samplesNs[refId];
    if (!refSamples?.length) continue;
    const refMedian = median(refSamples);

    const entries = workload.implementations
      .map((implId) => {
        const id = baselineCaseId(workload.id, implId, workload.n);
        const samples = run.samplesNs[id];
        const mem = run.memory[id];
        if (!samples?.length || !mem) return null;
        const med = median(samples);
        return { implId, impl: IMPLEMENTATIONS[implId], med, speed: refMedian / med, mem };
      })
      .filter((e): e is NonNullable<typeof e> => e !== null)
      .sort((a, b) => b.speed - a.speed);

    if (!entries.length) continue;

    const svgName = `workload-${workload.id}.svg`;
    await writeFile(
      join(directory, svgName),
      renderRows({
        title: workload.title,
        guide: workload.guide,
        columns: ["Speed", "Median", "Retained", "Allocs"],
        groups: [
          {
            title: `N = ${workload.n.toLocaleString("en-US")}`,
            rows: entries.map((e) => ({
              name: {
                input: e.impl.label,
                sub: e.impl.detail,
                tag: "",
                strong: e.implId === workload.primary,
              },
              marks: [{ value: e.speed, tone: e.impl.tone }],
              cells: [
                formatRatio(e.speed),
                formatNs(e.med),
                formatBytes(e.mem.retainedBytes),
                e.mem.allocCount.toLocaleString("en-US"),
              ],
              strong: e.implId === workload.primary,
              lead: e.implId === workload.primary && e.speed >= 1,
            })),
          },
        ],
        scale: speedScale(
          entries.map((e) => e.speed),
          workload.referenceLabel,
        ),
        legend: baselineLegend,
        axis: ["← slower", "faster →"],
      }),
    );

    sections.push(
      `## ${workload.title}\n\n![${workload.title}](${svgName})\n\n` +
        "| Implementation | Speed vs ref | Median | Peak heap | Retained heap | B / elem | Allocs |\n" +
        "|---|---:|---:|---:|---:|---:|---:|\n" +
        entries
          .map(
            (e) =>
              `| ${e.impl.label} | ${formatRatio(e.speed)} | ${formatNs(e.med)} | ${formatBytes(e.mem.peakBytes)} | ${formatBytes(e.mem.retainedBytes)} | ${e.mem.bytesPerElem.toFixed(1)} B | ${e.mem.allocCount.toLocaleString("en-US")} |`,
          )
          .join("\n"),
    );

    const retainedRows = entries
      .filter((e) => e.mem.retainedBytes > 0)
      .sort((a, b) => a.mem.bytesPerElem - b.mem.bytesPerElem);
    if (retainedRows.length >= 2) {
      for (const e of retainedRows) allMemValues.push(e.mem.bytesPerElem);
      memoryGroups.push({
        title: workload.title,
        rows: retainedRows.map((e) => ({
          name: {
            input: e.impl.label,
            sub: e.impl.detail,
            tag: "",
            strong: e.implId === workload.primary,
          },
          marks: [{ value: e.mem.bytesPerElem, tone: e.impl.tone }],
          cells: [
            `${e.mem.bytesPerElem.toFixed(1)} B`,
            formatBytes(e.mem.retainedBytes),
            e.mem.allocCount.toLocaleString("en-US"),
          ],
          strong: e.implId === workload.primary,
        })),
      });
    }
  }

  let memorySection = "";
  if (memoryGroups.length && allMemValues.length) {
    const low = 2 ** Math.floor(Math.log2(Math.max(1, Math.min(...allMemValues) * 0.85)));
    const high = 2 ** Math.ceil(Math.log2(Math.max(...allMemValues) * 1.15));
    const ticks = [];
    for (let v = low; v <= high; v *= 2) ticks.push({ value: v, label: `${v} B` });
    await writeFile(
      join(directory, "memory-overview.svg"),
      renderRows({
        title: "Resident heap memory per element",
        guide: "Deterministic operator new/delete tracking · absolute B/elem (lower is better)",
        columns: ["B / elem", "Retained", "Allocs"],
        groups: memoryGroups,
        scale: { low, high, ticks, clamp: false },
        legend: baselineLegend,
        axis: ["← less memory", "more memory →"],
      }),
    );
    memorySection =
      "## Memory footprint overview\n\n![Resident heap memory per element](memory-overview.svg)\n\n";
  }

  const markdown = `# Container baseline comparisons

Commit: \`${run.head.slice(0, 7)}\` (${run.dirty ? "dirty working tree" : "clean"}) · Compiler: \`${run.build.cxx_version}\` · CPU: \`${run.host.cpu}\`.

Wall time is normalized to each workload's fixed reference container (${run.repetitions} repetitions); resident heap memory is reported in absolute bytes/element (\`pyvec_bench_mem\`).

${memorySection}${sections.join("\n\n")}
`;
  await writeFile(join(directory, "index.md"), markdown);
  return {
    kind: "baselines",
    head: run.head,
    dirty: run.dirty,
    workloads: run.workloads.length,
    cases: run.cases.length,
  };
}
