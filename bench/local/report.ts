// SPDX-License-Identifier: MIT

import { readFile, writeFile } from "node:fs/promises";
import { join } from "node:path";
import { caseName } from "../catalog.ts";
import { formatBytes, formatNs, formatRatio } from "../format.ts";
import { formatChange } from "../plot/annotations.ts";
import { renderChanges } from "../plot/changes.ts";
import { renderRows } from "../plot/rows.ts";
import {
  type ComparisonSummary,
  hasMemoryImprovement,
  hasMemoryRegression,
  type LocalRun,
  type LocalSummary,
  summarizeComparison,
  summarizeLocal,
} from "./model.ts";

/** Render the paired time-change SVG shared by local and PR reports. */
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

/** Render the deterministic heap-memory change SVG shared by local and PR reports. */
export function renderMemoryChangesSvg(summary: ComparisonSummary, baseLabel: string): string {
  const peakHigher = summary.rows.filter((s) => s.memory.peakVerdict === "higher").length;
  const retainedHigher = summary.rows.filter((s) => s.memory.retainedVerdict === "higher").length;
  return renderChanges({
    title: {
      input: `Heap memory against ${baseLabel}`,
      sub: "deterministic operator new/delete counters",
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
          name: {
            ...caseName(s.id),
            strong: hasMemoryRegression(s),
          },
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

/** Render the shared one-line `std::vector<Note>` anchor summary when anchor cases are present. */
export function renderAnchorLine(summary: ComparisonSummary): string | null {
  if (!summary.anchors.length) return null;
  const rel = summary.relativeToStdVector
    .map(({ label, speed }) => `${label} **${formatRatio(speed)}**`)
    .join(" · ");
  const drift = summary.anchors
    .map((a) => `\`${a.id.split("/")[1]}\` ${formatChange(a.ratio - 1)}`)
    .join(", ");
  return rel
    ? `**vs \`std::vector<Note>\` (1×)**: ${rel} *(anchor A/B: ${drift})*`
    : `**\`std::vector<Note>\` anchor A/B**: ${drift}`;
}

/** Render the Markdown detail table shared by local and PR reports. */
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

/** Write a local comparison's time & memory SVG figures, Markdown report, and JSON summary. */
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
  const changesSvg = renderTimeChangesSvg(summary, baseLabel);
  const memorySvg = renderMemoryChangesSvg(summary, baseLabel);
  const anchorLine = renderAnchorLine(summary);

  const markdown = `# Local revision comparison

Baseline: \`${run.baseline}\` · Current HEAD: \`${run.head}\` (${run.dirty ? "dirty working tree" : "clean"}).

- **Timing**: adjacent AB/BA fresh-process Google Benchmark samples (ASLR \`${run.host.aslr}\`, CPU affinity \`${run.host.affinity}\`). Alerts require the entire 99% median interval outside \`0.95–1.05\`.
- **Memory**: deterministic \`pyvec_bench_mem\` counters (\`peak_bytes\`, \`retained_bytes\`, \`alloc_count\`) collected in a separate instrumented binary so timing has zero allocator-hook overhead. Alerts fire on > 2% and > 4 KiB (or > 4 allocations).
${anchorLine ? `\n${anchorLine}\n` : ""}
![Working tree against baseline](local.svg)

![Time change overview](changes.svg)

![Heap memory change overview](memory.svg)

${renderComparisonTable(summary.rows)}

## Provenance

\`\`\`json
${JSON.stringify({ ...run, samples: undefined }, null, 2)}
\`\`\`
`;

  await writeFile(join(directory, "local.svg"), localSvg);
  await writeFile(join(directory, "changes.svg"), changesSvg);
  await writeFile(join(directory, "memory.svg"), memorySvg);
  await writeFile(join(directory, "index.md"), markdown);
  await writeFile(join(directory, "summaries.json"), `${JSON.stringify(summary.rows, null, 2)}\n`);

  return {
    kind: "revision-comparison",
    protocol: run.protocol,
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
