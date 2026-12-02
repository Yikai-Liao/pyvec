// SPDX-License-Identifier: MIT

import { readFile } from "node:fs/promises";
import { join } from "node:path";
import { caseSection } from "./catalog.ts";
import type { GBenchOutput, MemoryObservation } from "./gbench.ts";
import type { BinaryPair, BuildProvenance } from "./workspace.ts";

export const PRACTICAL_THRESHOLD = 0.05;
export const MEMORY_PCT_THRESHOLD = 0.02;
export const MEMORY_BYTES_FLOOR = 4096;
export const MEMORY_ALLOCS_FLOOR = 4;

export function formatNs(ns: number): string {
  if (ns >= 1e6) return `${(ns / 1e6).toFixed(2)} ms`;
  if (ns >= 1e3) return `${(ns / 1e3).toFixed(2)} µs`;
  return `${ns.toFixed(1)} ns`;
}

export function formatBytes(bytes: number): string {
  if (bytes >= 1024 * 1024) return `${(bytes / (1024 * 1024)).toFixed(2)} MiB`;
  if (bytes >= 1024) return `${(bytes / 1024).toFixed(1)} KiB`;
  return `${Math.round(bytes)} B`;
}

export function formatRatio(value: number): string {
  return value >= 10 ? `${value.toFixed(1)}×` : `${value.toFixed(2)}×`;
}

export function median(values: number[]): number {
  if (!values.length) throw new Error("cannot summarize an empty sample");
  const sorted = values.toSorted((a, b) => a - b);
  const mid = sorted.length >> 1;
  return sorted.length % 2 ? sorted[mid] : (sorted[mid - 1] + sorted[mid]) / 2;
}

export function geomean(values: number[]): number {
  if (!values.length || values.some((v) => !Number.isFinite(v) || v <= 0))
    throw new Error("geometric mean requires positive values");
  return Math.exp(values.reduce((a, b) => a + Math.log(b), 0) / values.length);
}

/** Exact binomial 99% distribution-free median interval with ±5% practical alert threshold. */
export function summarizeRatios(ratios: number[]) {
  if (ratios.length < 10 || ratios.some((v) => !Number.isFinite(v) || v <= 0))
    throw new Error("Expected at least ten positive paired ratios");
  const sorted = ratios.toSorted((a, b) => a - b);
  const n = sorted.length;
  let probability = 2 ** -n;
  let tail = probability;
  let k = 0;
  while (k + 1 < n / 2) {
    const next = (probability * (n - k)) / (k + 1);
    if (2 * (tail + next) > 0.01) break;
    probability = next;
    tail += next;
    k++;
  }
  const low = sorted[k];
  const high = sorted[n - k - 1];
  const verdict: "faster" | "slower" | "within noise" =
    high < 1 - PRACTICAL_THRESHOLD
      ? "faster"
      : low > 1 + PRACTICAL_THRESHOLD
        ? "slower"
        : "within noise";
  return { ratio: median(sorted), low, high, verdict };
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
  samplesOverride?: number;
}

export interface PreparedPair extends RevisionPair {
  kind: "prepared-revisions";
}

export interface HostInfo {
  platform: string;
  release: string;
  arch: string;
  cpu: string;
  affinity: string;
  aslr: "disabled" | "uncontrolled";
}

export interface StdVectorRefs {
  scanNs?: number;
  packNoteNs?: number;
  copyOutNoteNs?: number;
  sortNs?: number;
  pushBackNs?: number;
  makeSharedNs?: number;
}

export interface LocalRun extends RevisionPair {
  kind: "revision-run";
  samples: Record<string, { baseline: number; current: number }[]>;
  sampleCounts: Record<string, number>;
  memory: Record<string, { baseline: MemoryObservation; current: MemoryObservation }>;
  stdVectorNs?: StdVectorRefs;
  host: HostInfo;
}

export interface BaselineRun {
  schema: 1;
  kind: "baselines";
  head: string;
  dirty: boolean;
  workloads: string[];
  repetitions: number;
  build: BuildProvenance;
  host: HostInfo;
  gbenchContext: GBenchOutput["context"];
  cases: string[];
  samplesNs: Record<string, number[]>;
  memory: Record<string, MemoryObservation>;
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

export function classifyMemoryDelta(
  baseline: number,
  current: number,
  floor: number,
): { ratio: number | null; verdict: MemoryVerdict } {
  if (baseline <= 0 && current <= 0) return { ratio: 1, verdict: "unchanged" };
  if (baseline <= 0) return { ratio: null, verdict: current > floor ? "higher" : "unchanged" };
  const ratio = current / baseline;
  if (Math.abs(current - baseline) <= floor) return { ratio, verdict: "unchanged" };
  if (ratio > 1 + MEMORY_PCT_THRESHOLD) return { ratio, verdict: "higher" };
  if (ratio < 1 - MEMORY_PCT_THRESHOLD) return { ratio, verdict: "lower" };
  return { ratio, verdict: "unchanged" };
}

export const hasMemoryRegression = (row: LocalSummary) =>
  row.memory.peakVerdict === "higher" ||
  row.memory.retainedVerdict === "higher" ||
  row.memory.allocVerdict === "higher";

export const hasMemoryImprovement = (row: LocalSummary) =>
  !hasMemoryRegression(row) &&
  (row.memory.peakVerdict === "lower" ||
    row.memory.retainedVerdict === "lower" ||
    row.memory.allocVerdict === "lower");

export async function readPrepared(directory: string): Promise<PreparedPair> {
  const pair = JSON.parse(await readFile(join(directory, "prepared.json"), "utf8"));
  if (
    pair.kind !== "prepared-revisions" ||
    pair.schema !== 1 ||
    pair.protocol !== "paired-gbench-v1" ||
    ["host", "samples", "sampleCounts", "memory"].some((field) => field in pair) ||
    !Array.isArray(pair.cases) ||
    !pair.cases.length ||
    new Set(pair.cases).size !== pair.cases.length ||
    !pair.binaryPaths?.baseline?.timing ||
    !pair.binaryPaths?.baseline?.memory ||
    !pair.binaryPaths?.current?.timing ||
    !pair.binaryPaths?.current?.memory
  )
    throw new Error("Expected an unmeasured prepared revision pair");
  return pair as PreparedPair;
}

export function summarizeLocal(
  run: Pick<LocalRun, "protocol" | "samples" | "sampleCounts" | "memory" | "cases">,
): LocalSummary[] {
  if (run.protocol !== "paired-gbench-v1") throw new Error("Unsupported comparison protocol");
  const { samples, sampleCounts, memory, cases } = run;
  const expected = [...cases].sort().join("\n");
  if (
    !samples ||
    !sampleCounts ||
    !memory ||
    !cases.length ||
    new Set(cases).size !== cases.length ||
    Object.keys(samples).sort().join("\n") !== expected ||
    Object.keys(sampleCounts).sort().join("\n") !== expected ||
    Object.keys(memory).sort().join("\n") !== expected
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
    const pair = memory[id];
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
      id,
      ...summarizeRatios(observations.map((s) => s.current / s.baseline)),
      baselineMedianNs: median(observations.map((s) => s.baseline)),
      currentMedianNs: median(observations.map((s) => s.current)),
      memory: {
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
      },
    };
  });
}

const STD_REFERENCE_ROWS = [
  ["scan", "flat", "scan/flat/100000", "scanNs"],
  ["scan", "paged", "scan/paged/100000", "scanNs"],
  ["scan", "indirect", "scan/indirect-shuffled/100000", "scanNs"],
  ["scan", "indirect, edited", "scan/indirect-edited/100000", "scanNs"],
  ["scan", "indirect, edited, then flattened", "scan/indirect-edited-flattened/100000", "scanNs"],
  ["pack", "flat", "scan/pack-flat/100000", "packNoteNs"],
  ["pack", "paged", "scan/pack-paged/100000", "packNoteNs"],
  ["pack", "indirect, edited", "scan/pack-indirect-edited/100000", "packNoteNs"],
  ["copy_out", "flat", "scan/copy-out-flat/100000", "copyOutNoteNs"],
  ["copy_out", "paged", "scan/copy-out-paged/100000", "copyOutNoteNs"],
  ["copy_out", "indirect, edited", "scan/copy-out-indirect-edited/100000", "copyOutNoteNs"],
  ["push_back", "flat", "alloc/push-back-flat/100000", "pushBackNs"],
  ["push_back", "paged", "alloc/push-back-paged/100000", "pushBackNs"],
  ["sort", "flat", "reorder/sort-flat-note/100000", "sortNs"],
  ["sort", "paged", "reorder/sort-paged-note/100000", "sortNs"],
  ["sort", "indirect, edited", "reorder/sort-indirect-edited/100000", "sortNs"],
  ["make_handle", "—", "alloc/make-pinned/100000", "makeSharedNs"],
] as const;

/** Single authoritative aggregate of per-case timing and memory verdicts from one host run. */
export function summarizeComparison(rows: LocalSummary[], stdVectorNs?: StdVectorRefs) {
  if (!rows.length) throw new Error("Comparison summary requires at least one case");
  const ordered = rows.toSorted(
    (a, b) => caseSection(a.id).order - caseSection(b.id).order || a.id.localeCompare(b.id),
  );
  const bySection = [...Map.groupBy(ordered, (row) => caseSection(row.id).title)];
  const slower = ordered.filter((r) => r.verdict === "slower").sort((a, b) => b.ratio - a.ratio);
  const faster = ordered.filter((r) => r.verdict === "faster").sort((a, b) => a.ratio - b.ratio);
  const memHigher = ordered.filter(hasMemoryRegression);
  const memLower = ordered.filter(hasMemoryImprovement);
  const peakRatios = ordered
    .map((r) => r.memory.peakRatio)
    .filter((v): v is number => v !== null && v > 0);
  const retainedRatios = ordered
    .map((r) => r.memory.retainedRatio)
    .filter((v): v is number => v !== null && v > 0);

  const byId = new Map(ordered.map((r) => [r.id, r]));
  const stdComparisons = STD_REFERENCE_ROWS.flatMap(([operation, storage, id, refKey]) => {
    const row = byId.get(id);
    if (!row || row.baselineMedianNs <= 0 || row.currentMedianNs <= 0) return [];
    const refNs = stdVectorNs?.[refKey];
    if (!refNs || refNs <= 0) return [];
    return [
      {
        operation,
        storage,
        reference: refKey === "makeSharedNs" ? "std::make_shared<Note>" : "std::vector<Note>",
        mainSpeed: refNs / row.baselineMedianNs,
        prSpeed: refNs / row.currentMedianNs,
      },
    ];
  });

  const parts = [
    ...(slower.length ? [`${slower.length} slower`] : []),
    ...(faster.length ? [`${faster.length} faster`] : []),
    ...(memHigher.length ? [`${memHigher.length} mem↑`] : []),
    ...(memLower.length ? [`${memLower.length} mem↓`] : []),
  ];
  return {
    rows: ordered,
    bySection,
    slower,
    faster,
    memHigher,
    memLower,
    regressions: slower.length + memHigher.length,
    timeGeomean: geomean(ordered.map((r) => r.ratio)),
    peakGeomean: peakRatios.length ? geomean(peakRatios) : 1,
    retainedGeomean: retainedRatios.length ? geomean(retainedRatios) : 1,
    stdComparisons,
    headline: parts.join(", ") || "no regression alert",
  };
}

export type ComparisonSummary = ReturnType<typeof summarizeComparison>;
