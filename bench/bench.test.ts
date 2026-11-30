// SPDX-License-Identifier: MIT

import assert from "node:assert/strict";
import { test } from "node:test";
import { catalog } from "./catalog.ts";
import { parseGBenchJson } from "./gbench.ts";
import {
  classifyMemoryDelta,
  type LocalSummary,
  shardCases,
  summarizeComparison,
} from "./local/model.ts";
import { renderMemoryChangesSvg, renderTimeChangesSvg } from "./local/report.ts";
import { loadPlan, resolvePlanCases } from "./plan.ts";
import { renderPrMarkdown } from "./pr/publish.ts";
import { geomean, median, summarizeRatios } from "./statistics.ts";

test("statistics: median, geomean, and 99% distribution-free ratio intervals", () => {
  assert.equal(median([3, 1, 2]), 2);
  assert.equal(median([4, 1, 3, 2]), 2.5);
  assert.ok(Math.abs(geomean([2, 8]) - 4) < 1e-12);

  const slower = summarizeRatios(Array.from({ length: 13 }, () => 1.15));
  assert.equal(slower.verdict, "slower");
  assert.ok(slower.low > 1.05);

  const faster = summarizeRatios(Array.from({ length: 13 }, () => 0.85));
  assert.equal(faster.verdict, "faster");
  assert.ok(faster.high < 0.95);

  const quiet = summarizeRatios([0.98, 1.01, 0.99, 1.02, 1.0, 0.99, 1.01, 1.0, 0.98, 1.02, 1.0]);
  assert.equal(quiet.verdict, "within noise");
});

test("catalog and preset plans load and resolve disjoint shards", async () => {
  for (const preset of ["smoke", "local", "pr", "baselines"]) {
    const plan = await loadPlan(preset);
    const cases = resolvePlanCases(plan);
    assert.ok(cases.length > 0, `preset ${preset} should resolve cases`);
  }
  const allPr = resolvePlanCases(await loadPlan("pr"));
  assert.equal(allPr.length, catalog.cases.length);

  const s1 = shardCases(allPr, 1, 2);
  const s2 = shardCases(allPr, 2, 2);
  assert.equal(s1.length + s2.length, allPr.length);
  assert.deepEqual([...s1, ...s2].sort(), [...allPr].sort());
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
          name: "memory/footprint-paged/100000",
          run_name: "memory/footprint-paged/100000",
          run_type: "iteration",
          iterations: 1,
          real_time: 950000,
          cpu_time: 940000,
          time_unit: "ns",
          peak_bytes: 2413664,
          retained_bytes: 1213664,
          retained_allocs: 392,
          alloc_bytes: 2413664,
          alloc_count: 393,
          bytes_per_elem: 12.13664,
        },
      ],
    }),
  );
  assert.equal(parsed.benchmarks[0].retained_bytes, 1213664);
  assert.equal(parsed.benchmarks[0].alloc_count, 393);
});

test("memory verdict respects percentage threshold and byte floor", () => {
  // Small absolute change below 4 KiB floor stays unchanged.
  assert.equal(classifyMemoryDelta(1000, 2000, 4096).verdict, "unchanged");
  // > 2% and > 4 KiB triggers higher/lower alerts.
  assert.equal(classifyMemoryDelta(1_000_000, 1_050_000, 4096).verdict, "higher");
  assert.equal(classifyMemoryDelta(1_000_000, 950_000, 4096).verdict, "lower");
  // Within ±2% stays unchanged.
  assert.equal(classifyMemoryDelta(1_000_000, 1_010_000, 4096).verdict, "unchanged");
});

test("shared comparison summary renders time SVG, memory SVG, and PR Markdown", () => {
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
    {
      id: "anchor/std-vector-scan/100000",
      ratio: 1.08,
      low: 1.06,
      high: 1.1,
      verdict: "slower",
      baselineMedianNs: 15000,
      currentMedianNs: 16200,
      memory: {
        baselinePeakBytes: 1_200_000,
        currentPeakBytes: 1_200_000,
        peakRatio: 1,
        peakVerdict: "unchanged",
        baselineRetainedBytes: 1_200_000,
        currentRetainedBytes: 1_200_000,
        retainedRatio: 1,
        retainedVerdict: "unchanged",
        baselineAllocCount: 1,
        currentAllocCount: 1,
        allocDelta: 0,
        allocVerdict: "unchanged",
      },
    },
  ];
  const summary = summarizeComparison(rows);
  assert.equal(summary.faster.length, 1);
  assert.equal(summary.memHigher.length, 1);
  // Anchor drift does not count as a pyvec regression.
  assert.equal(summary.regressions, 1);
  assert.equal(summary.anchors.length, 1);
  assert.equal(summary.relativeToStdVector.length, 1);
  assert.ok(Math.abs(summary.relativeToStdVector[0].speed - 16200 / 40500) < 1e-9);

  const timeSvg = renderTimeChangesSvg(summary, "main");
  const memSvg = renderMemoryChangesSvg(summary, "main");
  assert.match(timeSvg, /Paged scan/);
  assert.match(timeSvg, /STD::VECTOR BASELINE/);
  assert.match(memSvg, /Peak heap/);
  assert.match(memSvg, /Retained heap/);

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
  assert.match(md, /vs `std::vector<Note>`/);
  assert.match(md, /changes\.svg/);
  assert.match(md, /memory\.svg/);
});
