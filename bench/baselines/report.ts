// SPDX-License-Identifier: MIT

import { readFile, writeFile } from "node:fs/promises";
import { join } from "node:path";
import { baselineCaseId, implementationEntry, workloadEntry } from "../catalog.ts";
import { formatBytes, formatNs, formatRatio } from "../format.ts";
import { type PlotRow, type RowChart, renderRows, type Swatch } from "../plot/rows.ts";
import { median } from "../statistics.ts";
import type { BaselineRun } from "./runner.ts";

const RATIO_LIMIT = 32;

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

const legendEntries: [Swatch[], string][] = [
  [["primary"], "PyVec primary"],
  [["alternate"], "PyVec paged"],
  [["secondary"], "PyVec indirect"],
  [["comparison"], "STL baseline"],
];

/** Render baseline speed and memory SVG charts + Markdown summary from `baselines.json`. */
export async function renderBaselineReport(directory: string, input?: BaselineRun) {
  const run =
    input ?? (JSON.parse(await readFile(join(directory, "baselines.json"), "utf8")) as BaselineRun);
  if (run.schema !== 1 || run.kind !== "baselines")
    throw new Error("Unsupported baselines result schema");

  const figureSections: string[] = [];
  const memoryGroups: { title: string; rows: PlotRow[] }[] = [];
  const allMemValues: number[] = [];

  for (const workloadId of run.plan.workloads) {
    const workload = workloadEntry(workloadId);
    const n = workload.headline_n;
    const refId = baselineCaseId(workload.id, workload.reference, n);
    const refSamples = run.samplesNs[refId];
    if (!refSamples?.length) continue;
    const refMedian = median(refSamples);

    const entries = workload.implementations
      .map((implId) => {
        const id = baselineCaseId(workload.id, implId, n);
        const samples = run.samplesNs[id];
        const mem = run.memory[id];
        if (!samples?.length || !mem) return null;
        const med = median(samples);
        const speed = refMedian / med;
        const impl = implementationEntry(implId);
        return { implId, impl, med, speed, mem };
      })
      .filter((e): e is NonNullable<typeof e> => e !== null)
      .sort((a, b) => b.speed - a.speed);

    if (!entries.length) continue;

    const svgName = `workload-${workload.id}.svg`;
    const speedSvg = renderRows({
      title: workload.title,
      guide: workload.guide,
      columns: ["Speed", "Median", "Retained", "Allocs"],
      groups: [
        {
          title: `N = ${n.toLocaleString("en-US")}`,
          rows: entries.map((e) => ({
            name: {
              input: e.impl.label,
              sub: e.impl.detail,
              tag: "",
              strong: e.implId === workload.primary,
            },
            marks: [{ value: e.speed, tone: e.impl.tone, implementation: e.implId }],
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
        workload.reference_label,
      ),
      legend: legendEntries,
      axis: ["← slower", "faster →"],
    });
    await writeFile(join(directory, svgName), speedSvg);

    const tableRows = entries.map(
      (e) =>
        `| ${e.impl.label} | ${formatRatio(e.speed)} | ${formatNs(e.med)} | ${formatBytes(e.mem.peakBytes)} | ${formatBytes(e.mem.retainedBytes)} | ${e.mem.bytesPerElem.toFixed(1)} B | ${e.mem.allocCount.toLocaleString("en-US")} |`,
    );
    figureSections.push(
      `## ${workload.title}\n\n![${workload.title}](${svgName})\n\n` +
        "| Implementation | Speed vs ref | Median | Peak heap | Retained heap | B / elem | Allocs |\n" +
        "|---|---:|---:|---:|---:|---:|---:|\n" +
        tableRows.join("\n"),
    );

    // Collect absolute resident heap memory per element (platform-independent; no normalization).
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
          marks: [{ value: e.mem.bytesPerElem, tone: e.impl.tone, implementation: e.implId }],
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
    for (let v = low; v <= high; v *= 2) {
      ticks.push({ value: v, label: `${v} B` });
    }
    const memSvg = renderRows({
      title: "Resident heap memory per element",
      guide:
        "Deterministic operator new/delete tracking · absolute B/elem (lower bytes & fewer allocs are better)",
      columns: ["B / elem", "Retained", "Allocs"],
      groups: memoryGroups,
      scale: { low, high, ticks, clamp: false },
      legend: legendEntries,
      axis: ["← less memory", "more memory →"],
    });
    await writeFile(join(directory, "memory-overview.svg"), memSvg);
    memorySection =
      "## Memory footprint overview\n\n![Resident heap memory per element](memory-overview.svg)\n\n";
  }

  const markdown = `# Container baseline comparisons

Commit: \`${run.head.slice(0, 7)}\` (${run.dirty ? "dirty working tree" : "clean"}) · Compiler: \`${run.build.cxx_version}\` · CPU: \`${run.host.cpu}\`.

Each workload compares \`pyvec\` storage modes against C++ standard library containers (\`std::vector<T>\`, \`std::deque<T>\`, \`std::vector<std::shared_ptr<T>>\`, \`std::make_shared<T>\`) on both wall time (Google Benchmark JSON, ${run.plan.repetitions} repetitions) and exact heap memory (\`pyvec_bench_mem\`).

${memorySection}${figureSections.join("\n\n")}
`;

  await writeFile(join(directory, "index.md"), markdown);
  return {
    kind: "baselines",
    head: run.head,
    dirty: run.dirty,
    workloads: run.plan.workloads.length,
    cases: run.cases.length,
  };
}
