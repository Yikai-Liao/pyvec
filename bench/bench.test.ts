// SPDX-License-Identifier: MIT

import assert from "node:assert/strict";
import { test } from "node:test";
import { PR_CASES, resolveBaselineCases, resolvePrCases } from "./catalog.ts";
import { parseCpuList } from "./cli.ts";
import { parseGBenchJson } from "./gbench.ts";
import {
  classifyMemoryDelta,
  geomean,
  type LocalSummary,
  median,
  summarizeComparison,
  summarizeRatios,
} from "./model.ts";
import { renderPrMarkdown } from "./publish.ts";
import { renderMemoryChangesSvg, renderTimeChangesSvg } from "./report.ts";

test("statistics: 99% interval verdict rejects median-only alerts", () => {
  assert.equal(median([3, 1, 2]), 2);
  assert.equal(median([4, 1, 3, 2]), 2.5);
  assert.ok(Math.abs(geomean([2, 8]) - 4) < 1e-12);

  // Entire 99% interval outside ±5% alerts as slower / faster.
  const slower = summarizeRatios(Array.from({ length: 13 }, () => 1.15));
  assert.equal(slower.verdict, "slower");
  assert.ok(slower.low > 1.05);

  const faster = summarizeRatios(Array.from({ length: 13 }, () => 0.85));
  assert.equal(faster.verdict, "faster");
  assert.ok(faster.high < 0.95);

  // Median crosses +5% (1.10), but 99% lower bound is 1.00 <= 1.05: must stay within noise.
  const medianOnlySlower = summarizeRatios([
    1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.1, 1.1, 1.1, 1.1, 1.1, 1.1, 1.1,
  ]);
  assert.equal(medianOnlySlower.ratio, 1.1);
  assert.equal(medianOnlySlower.low, 1.0);
  assert.equal(medianOnlySlower.verdict, "within noise");

  // Mirror: median crosses -5% (0.90), but 99% upper bound is 1.00 >= 0.95: must stay within noise.
  const medianOnlyFaster = summarizeRatios([
    0.9, 0.9, 0.9, 0.9, 0.9, 0.9, 0.9, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0,
  ]);
  assert.equal(medianOnlyFaster.ratio, 0.9);
  assert.equal(medianOnlyFaster.high, 1.0);
  assert.equal(medianOnlyFaster.verdict, "within noise");
});

test("parseCpuList accepts single CPUs and ranges while rejecting inverted or malformed lists", () => {
  for (const valid of ["0", "3", "0-3", "0,2-3", "1,4,6-7"]) {
    assert.equal(parseCpuList(valid), valid);
  }
  for (const invalid of ["", "3-0", "0-", "-2", "0,,2", "cpu0", "0-1-2"]) {
    assert.throws(() => parseCpuList(invalid));
  }
});

test("catalog presets resolve expected PR and baseline cases", () => {
  const prCases = resolvePrCases({ preset: "pr" });
  assert.equal(PR_CASES.length, 32);
  assert.equal(prCases.length, PR_CASES.length);
  assert.ok(prCases.includes("scan/indirect-edited/100000"));
  assert.ok(prCases.includes("scan/indirect-edited-flattened/100000"));
  assert.ok(prCases.includes("scan/pack-flat/100000"));
  assert.ok(prCases.includes("scan/copy-out-flat/100000"));
  assert.ok(prCases.includes("flatten/indirect-edited/100000"));
  assert.ok(prCases.includes("reorder/sort-flat-note/100000"));
  assert.ok(prCases.includes("reorder/sort-indirect-edited/100000"));
  assert.ok(prCases.includes("mutate/edit-paged/100000"));
  assert.ok(resolvePrCases({ preset: "smoke" }).includes("scan/flat/100000"));
  assert.ok(resolveBaselineCases().includes("baseline/scan-note/std-vector/100000"));
  assert.ok(resolveBaselineCases().includes("baseline/scan-note/pyvec-indirect-edited/100000"));
});

test("gbench JSON parser decodes timing and memory UserCounters", () => {
  const parsed = parseGBenchJson(
    JSON.stringify({
      context: {
        date: "2026-11-30T16:00:00+08:00",
        host_name: "ci",
        num_cpus: 4,
        library_version: "v1.9.1",
        library_build_type: "release",
      },
      benchmarks: [
        {
          name: "alloc/promote-note/100000",
          run_name: "alloc/promote-note/100000",
          run_type: "iteration",
          iterations: 1,
          real_time: 530000,
          cpu_time: 528000,
          time_unit: "ns",
          peak_bytes: 1213664,
          retained_bytes: 1213664,
          retained_allocs: 392,
          alloc_bytes: 1213664,
          alloc_count: 392,
          bytes_per_elem: 12.13664,
        },
      ],
    }),
  );
  assert.equal(parsed.benchmarks[0].retained_bytes, 1213664);
  assert.equal(parsed.benchmarks[0].alloc_count, 392);
});

test("memory verdict respects percentage threshold and byte floor", () => {
  assert.equal(classifyMemoryDelta(1000, 2000, 4096).verdict, "unchanged");
  assert.equal(classifyMemoryDelta(1_000_000, 1_050_000, 4096).verdict, "higher");
  assert.equal(classifyMemoryDelta(1_000_000, 950_000, 4096).verdict, "lower");
  assert.equal(classifyMemoryDelta(1_000_000, 1_010_000, 4096).verdict, "unchanged");
});

test("comparison summary computes main and PR speeds against std references and renders SVGs + Markdown", () => {
  const rows: LocalSummary[] = [
    {
      id: "scan/paged/100000",
      ratio: 0.9,
      low: 0.88,
      high: 0.92,
      verdict: "faster",
      baselineMedianNs: 45000,
      currentMedianNs: 40500,
      memory: {
        baselinePeakBytes: 2_413_664,
        currentPeakBytes: 2_413_664,
        peakRatio: 1,
        peakVerdict: "unchanged",
        baselineRetainedBytes: 1_213_664,
        currentRetainedBytes: 1_213_664,
        retainedRatio: 1,
        retainedVerdict: "unchanged",
        baselineAllocCount: 393,
        currentAllocCount: 393,
        allocDelta: 0,
        allocVerdict: "unchanged",
      },
    },
    {
      id: "memory/reclaim-slice/100000",
      ratio: 1.01,
      low: 0.99,
      high: 1.03,
      verdict: "within noise",
      baselineMedianNs: 1_000_000,
      currentMedianNs: 1_010_000,
      memory: {
        baselinePeakBytes: 2_413_664,
        currentPeakBytes: 2_600_000,
        peakRatio: 2_600_000 / 2_413_664,
        peakVerdict: "higher",
        baselineRetainedBytes: 1_102_624,
        currentRetainedBytes: 1_102_624,
        retainedRatio: 1,
        retainedVerdict: "unchanged",
        baselineAllocCount: 396,
        currentAllocCount: 396,
        allocDelta: 0,
        allocVerdict: "unchanged",
      },
    },
  ];
  const summary = summarizeComparison(rows, { scanNs: 16200 });
  assert.equal(summary.faster.length, 1);
  assert.equal(summary.memHigher.length, 1);
  assert.equal(summary.regressions, 1);
  assert.deepEqual(summary.stdComparisons, [
    {
      operation: "scan",
      storage: "paged",
      reference: "std::vector<Note>",
      mainSpeed: 16200 / 45000,
      prSpeed: 16200 / 40500,
    },
  ]);

  const pushBack = { ...rows[0], id: "alloc/push-back-flat/100000" };
  const oldRunSummary = summarizeComparison([...rows, pushBack], { scanNs: 16200 });
  assert.deepEqual(oldRunSummary.stdComparisons, summary.stdComparisons);

  const flattened = { ...rows[0], id: "scan/indirect-edited-flattened/100000" };
  const flattenRun = summarizeComparison([...rows, flattened], { scanNs: 16200 });
  assert.deepEqual(flattenRun.stdComparisons[1], {
    ...summary.stdComparisons[0],
    storage: "indirect, edited, then flattened",
  });

  assert.doesNotMatch(renderTimeChangesSvg(summary, "main"), /std::vector/);
  assert.match(renderMemoryChangesSvg(summary, "main"), /less memory/);

  const md = renderPrMarkdown({
    summary,
    hash: "abcdef1234567",
    baseHash: "1234567abcdef",
    baseRef: "main",
    runUrl: "https://example.test/runs/1",
    timeChartUrl: "https://example.test/changes.svg",
    memoryChartUrl: "https://example.test/memory.svg",
  });
  assert.match(md, /\[!CAUTION\]/);
  assert.match(md, /\[!TIP\]/);
  assert.ok(md.includes("| Operation | Storage | Reference | main | PR |"));
  assert.ok(md.includes("| scan | paged | `std::vector<Note>` | 0.36× | 0.40× |"));
});
