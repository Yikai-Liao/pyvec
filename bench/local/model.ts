// SPDX-License-Identifier: MIT

import { readFile } from "node:fs/promises";
import { join } from "node:path";
import { caseSampling, caseSection } from "../catalog.ts";
import type { MemoryObservation } from "../gbench.ts";
import { type PrPlan, parsePlan } from "../plan.ts";
import { geomean, median, summarizeRatios } from "../statistics.ts";
import type { BinaryPair, BuildProvenance } from "../workspace.ts";

/** One deterministic partition of a complete case inventory. */
export interface Shard {
  index: number;
  count: number;
  allCases: string[];
}

/** Balance complete cases across shards by estimated sampling time. */
export function shardCases(cases: string[], index: number, count: number): string[] {
  if (
    !Number.isInteger(count) ||
    count < 1 ||
    count > cases.length ||
    !Number.isInteger(index) ||
    index < 1 ||
    index > count ||
    new Set(cases).size !== cases.length
  )
    throw new Error("Invalid benchmark shard");
  const lanes: string[][] = Array.from({ length: count }, () => []);
  const weights = lanes.map(() => 0);
  const weight = (id: string) => {
    const budget = caseSampling(id);
    return budget.samples * (budget.warmup_seconds + budget.min_time_seconds);
  };
  for (const id of cases.toSorted((a, b) => weight(b) - weight(a) || a.localeCompare(b))) {
    const lane = weights.indexOf(Math.min(...weights));
    lanes[lane].push(id);
    weights[lane] += weight(id);
  }
  return lanes[index - 1].sort();
}

export interface RevisionPair {
  schema: 1;
  protocol: "paired-gbench-v1";
  baseline: string;
  head: string;
  dirty: boolean;
  source: { baseline: string; current: string; harness: string; catalog: string };
  binaries: { baseline: BinaryPair; current: BinaryPair };
  binaryPaths: { baseline: BinaryPair; current: BinaryPair };
  builds: { baseline: BuildProvenance; current: BuildProvenance };
  cases: string[];
}

export interface PreparedPair extends RevisionPair {
  kind: "prepared-revisions";
  plan: PrPlan;
}

export interface PairedSample {
  baseline: number;
  current: number;
}

export interface PairedMemory {
  baseline: MemoryObservation;
  current: MemoryObservation;
}

export interface LocalRun extends RevisionPair {
  plan: PrPlan;
  samples: Record<string, PairedSample[]>;
  sampleCounts: Record<string, number>;
  memory: Record<string, PairedMemory>;
  host: {
    platform: string;
    release: string;
    arch: string;
    cpu: string;
    affinity: string;
    aslr: "disabled" | "uncontrolled";
  };
  shard?: Shard;
}

export type MemoryVerdict = "higher" | "lower" | "unchanged";

export interface MemoryDelta {
  baselinePeakBytes: number;
  currentPeakBytes: number;
  peakRatio: number | null;
  peakVerdict: MemoryVerdict;
  baselineRetainedBytes: number;
  currentRetainedBytes: number;
  retainedRatio: number | null;
  retainedVerdict: MemoryVerdict;
  baselineAllocCount: number;
  currentAllocCount: number;
  allocDelta: number;
  allocVerdict: MemoryVerdict;
}

export interface LocalSummary {
  id: string;
  ratio: number;
  low: number;
  high: number;
  verdict: "faster" | "slower" | "within noise";
  baselineMedianNs: number;
  currentMedianNs: number;
  memory: MemoryDelta;
}

/** Deterministic memory verdict: alert on > 2% AND > 4 KiB (bytes) or > 2% AND > 4 allocs. */
export const MEMORY_PCT_THRESHOLD = 0.02;
export const MEMORY_BYTES_FLOOR = 4096;
export const MEMORY_ALLOCS_FLOOR = 4;

export function classifyMemoryDelta(
  baseline: number,
  current: number,
  floor: number,
): { ratio: number | null; verdict: MemoryVerdict } {
  const diff = current - baseline;
  if (baseline <= 0 && current <= 0) return { ratio: 1, verdict: "unchanged" };
  if (baseline <= 0) return { ratio: null, verdict: current > floor ? "higher" : "unchanged" };
  const ratio = current / baseline;
  if (Math.abs(diff) <= floor) return { ratio, verdict: "unchanged" };
  if (ratio > 1 + MEMORY_PCT_THRESHOLD) return { ratio, verdict: "higher" };
  if (ratio < 1 - MEMORY_PCT_THRESHOLD) return { ratio, verdict: "lower" };
  return { ratio, verdict: "unchanged" };
}

export function summarizeMemoryPair(pair: PairedMemory): MemoryDelta {
  const peak = classifyMemoryDelta(
    pair.baseline.peakBytes,
    pair.current.peakBytes,
    MEMORY_BYTES_FLOOR,
  );
  const retained = classifyMemoryDelta(
    pair.baseline.retainedBytes,
    pair.current.retainedBytes,
    MEMORY_BYTES_FLOOR,
  );
  const alloc = classifyMemoryDelta(
    pair.baseline.allocCount,
    pair.current.allocCount,
    MEMORY_ALLOCS_FLOOR,
  );
  return {
    baselinePeakBytes: pair.baseline.peakBytes,
    currentPeakBytes: pair.current.peakBytes,
    peakRatio: peak.ratio,
    peakVerdict: peak.verdict,
    baselineRetainedBytes: pair.baseline.retainedBytes,
    currentRetainedBytes: pair.current.retainedBytes,
    retainedRatio: retained.ratio,
    retainedVerdict: retained.verdict,
    baselineAllocCount: pair.baseline.allocCount,
    currentAllocCount: pair.current.allocCount,
    allocDelta: pair.current.allocCount - pair.baseline.allocCount,
    allocVerdict: alloc.verdict,
  };
}

/** Read and validate frozen preparation metadata. */
export async function readPrepared(directory: string): Promise<PreparedPair> {
  const pair = JSON.parse(await readFile(join(directory, "prepared.json"), "utf8"));
  if (
    pair.kind !== "prepared-revisions" ||
    pair.schema !== 1 ||
    pair.protocol !== "paired-gbench-v1" ||
    ["host", "shard", "samples", "sampleCounts", "memory"].some((field) => field in pair) ||
    !Array.isArray(pair.cases) ||
    !pair.cases.length ||
    new Set(pair.cases).size !== pair.cases.length ||
    !pair.builds?.baseline ||
    !pair.builds?.current ||
    !pair.binaryPaths?.baseline?.timing ||
    !pair.binaryPaths?.baseline?.memory ||
    !pair.binaryPaths?.current?.timing ||
    !pair.binaryPaths?.current?.memory
  )
    throw new Error("Expected an unmeasured prepared revision pair");
  const plan = parsePlan(pair.plan);
  if (plan.kind !== "pr") throw new Error("Prepared revision pair requires a PR plan");
  pair.plan = plan;
  return pair as PreparedPair;
}

/** Summarize paired timing and deterministic memory observations for one run or shard. */
export function summarizeLocal(
  run: Pick<LocalRun, "protocol" | "samples" | "sampleCounts" | "memory" | "cases">,
): LocalSummary[] {
  if (run.protocol !== "paired-gbench-v1") throw new Error("Unsupported comparison protocol");
  const { samples, sampleCounts, memory, cases } = run;
  const expectedKeyOrder = [...cases].sort().join("\n");
  if (
    !samples ||
    !sampleCounts ||
    !memory ||
    !cases.length ||
    new Set(cases).size !== cases.length ||
    Object.keys(samples).sort().join("\n") !== expectedKeyOrder ||
    Object.keys(sampleCounts).sort().join("\n") !== expectedKeyOrder ||
    Object.keys(memory).sort().join("\n") !== expectedKeyOrder
  )
    throw new Error("Incomplete paired samples, memory observations, or budgets");
  return cases.map((id) => {
    const count = sampleCounts[id];
    const observations = samples[id];
    if (
      !Number.isSafeInteger(count) ||
      count < 10 ||
      !Array.isArray(observations) ||
      observations.length !== count ||
      observations.some((s) => ![s.baseline, s.current].every((v) => Number.isFinite(v) && v > 0))
    )
      throw new Error(`Invalid paired sample budget or observation for ${id}`);
    return {
      id,
      ...summarizeRatios(observations.map((s) => s.current / s.baseline)),
      baselineMedianNs: median(observations.map((s) => s.baseline)),
      currentMedianNs: median(observations.map((s) => s.current)),
      memory: summarizeMemoryPair(memory[id]),
    };
  });
}

export function isAnchorCase(id: string): boolean {
  return id.startsWith("anchor/");
}

export function hasMemoryRegression(row: LocalSummary): boolean {
  return (
    row.memory.peakVerdict === "higher" ||
    row.memory.retainedVerdict === "higher" ||
    row.memory.allocVerdict === "higher"
  );
}

export function hasMemoryImprovement(row: LocalSummary): boolean {
  return (
    !hasMemoryRegression(row) &&
    (row.memory.peakVerdict === "lower" ||
      row.memory.retainedVerdict === "lower" ||
      row.memory.allocVerdict === "lower")
  );
}

/** Single authoritative aggregate of per-case timing and memory verdicts for local and PR reports.
 *
 * `anchor/*` cases are retained in `rows` and `bySection` for visibility and relative speed,
 * while excluded from `pyvec`'s aggregate geometric means and regression verdicts.
 */
export function summarizeComparison(rows: LocalSummary[]) {
  if (!rows.length) throw new Error("Comparison summary requires at least one case");
  const ordered = rows.toSorted(
    (a, b) => caseSection(a.id).order - caseSection(b.id).order || a.id.localeCompare(b.id),
  );
  const bySection = [...Map.groupBy(ordered, (row) => caseSection(row.id).title)];
  const subject = ordered.filter((r) => !isAnchorCase(r.id));
  const anchors = ordered.filter((r) => isAnchorCase(r.id));
  const metricRows = subject.length ? subject : ordered;
  const slower = subject.filter((r) => r.verdict === "slower").sort((a, b) => b.ratio - a.ratio);
  const faster = subject.filter((r) => r.verdict === "faster").sort((a, b) => a.ratio - b.ratio);
  const memHigher = subject.filter(hasMemoryRegression);
  const memLower = subject.filter(hasMemoryImprovement);
  const peakRatios = metricRows
    .map((r) => r.memory.peakRatio)
    .filter((v): v is number => v !== null && v > 0);
  const retainedRatios = metricRows
    .map((r) => r.memory.retainedRatio)
    .filter((v): v is number => v !== null && v > 0);

  const timeGeo = geomean(metricRows.map((r) => r.ratio));
  const peakGeo = peakRatios.length ? geomean(peakRatios) : 1;
  const retainedGeo = retainedRatios.length ? geomean(retainedRatios) : 1;

  const byId = new Map(ordered.map((r) => [r.id, r]));
  const scanAnchor = byId.get("anchor/std-vector-scan/100000");
  const sortAnchor = byId.get("anchor/std-vector-sort/100000");
  const speedVs = (targetId: string, anchor: LocalSummary | undefined, label: string) => {
    const target = byId.get(targetId);
    if (!anchor || !target || target.currentMedianNs <= 0) return [];
    return [{ label, speed: anchor.currentMedianNs / target.currentMedianNs }];
  };
  const relativeToStdVector = [
    ...speedVs("scan/flat/100000", scanAnchor, "scan flat"),
    ...speedVs("scan/paged/100000", scanAnchor, "scan paged"),
    ...speedVs("scan/indirect-shuffled/100000", scanAnchor, "scan indirect"),
    ...speedVs("reorder/sort-paged-note/100000", sortAnchor, "sort paged"),
  ];

  const parts = [
    ...(slower.length ? [`${slower.length} slower`] : []),
    ...(faster.length ? [`${faster.length} faster`] : []),
    ...(memHigher.length ? [`${memHigher.length} mem↑`] : []),
    ...(memLower.length ? [`${memLower.length} mem↓`] : []),
  ];
  return {
    rows: ordered,
    bySection,
    anchors,
    slower,
    faster,
    memHigher,
    memLower,
    regressions: slower.length + memHigher.length,
    timeGeomean: timeGeo,
    peakGeomean: peakGeo,
    retainedGeomean: retainedGeo,
    relativeToStdVector,
    headline: parts.join(", ") || "no regression alert",
  };
}

export type ComparisonSummary = ReturnType<typeof summarizeComparison>;
