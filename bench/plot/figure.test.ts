// SPDX-License-Identifier: MIT

import assert from "node:assert/strict";
import { test } from "node:test";
import { parseHTML } from "linkedom/worker";
import { label } from "./annotations.ts";
import { renderChanges } from "./changes.ts";
import { type CurveChart, renderCurves } from "./curves.ts";
import { renderFigure } from "./figure.ts";
import { type RowChart, renderRows } from "./rows.ts";
import { theme } from "./theme.ts";
import { renderTrends } from "./trends.ts";

test("standalone figures keep readable colours without CSS variable support", () => {
  const svg = renderFigure(
    { width: 240, height: 100, title: "Timing", description: "Measured values" },
    [{ marks: [label("Serial", 24, 36)] }],
  );
  const { document } = parseHTML(svg);
  const panel = document.querySelector("g[aria-label='rect']")!;
  const text = document.querySelector("g[aria-label='text']")!;
  assert.equal(panel.getAttribute("fill"), theme.palette.light.panel);
  assert.equal(panel.getAttribute("stroke"), theme.palette.light.border);
  assert.equal(text.getAttribute("fill"), theme.palette.light.ink);
  assert.doesNotMatch(svg, /(?:fill|stroke)="var\(/);
  assert.match(svg, /prefers-color-scheme: dark/);
  assert.ok(svg.includes(theme.palette.dark.ink));
  assert.ok(svg.includes(theme.palette.dark.panel));
});

function rowChart(value = 2): RowChart {
  return {
    title: "t",
    guide: "g",
    columns: ["Speed"],
    groups: [
      {
        title: "",
        rows: [
          {
            name: { input: "a", sub: "", tag: "" },
            marks: [{ value, tone: "primary" }],
            cells: ["x"],
          },
        ],
      },
    ],
    scale: { low: 1 / 4, high: 4, ticks: [{ value: 1, label: "1" }], origin: 1, clamp: true },
    legend: [[["primary"], "PyVec"]],
    axis: ["slower", "faster"],
  };
}

test("a row chart that draws an off-scale triangle explains it in its legend", () => {
  assert.match(renderRows(rowChart(64)), /off-scale, value in table/);
  assert.doesNotMatch(renderRows(rowChart()), /off-scale/);
});

test("SVG XML serialization escapes C++ angle brackets inside attribute values", () => {
  const chart = rowChart();
  chart.groups[0].title = "Scan · ref = std::vector<Note>";
  chart.columns = ["vs std::vector<Note>"];
  const svg = renderRows(chart);
  assert.match(svg, /<svg /);
  assert.doesNotMatch(svg, /="[^"]*<[^"]*"/);
  assert.match(svg, /std::vector&lt;Note&gt;/);
});

test("long reference labels are placed clear of the neighbouring speed ticks", () => {
  const chart = rowChart();
  chart.scale.ticks = [
    { value: 0.95, label: "0.95×" },
    { value: 1, label: "std::vector<std::shared_ptr<T>>" },
    { value: 1.05, label: "1.05×" },
  ];
  const { document } = parseHTML(renderRows(chart));
  const labelY = (text: string) => {
    const element = [...document.querySelectorAll("text")].find((el) => el.textContent === text);
    const y = element?.getAttribute("transform")?.match(/^translate\([^,]+,([^)]+)\)$/)?.[1];
    assert.ok(y, `Missing position for ${text}`);
    return Number(y);
  };
  const referenceY = labelY("std::vector<std::shared_ptr<T>>");
  for (const tick of ["0.95×", "1.05×"]) {
    assert.ok(referenceY - labelY(tick) >= theme.font.tiny);
  }
});

test("change and trend charts render deterministic MIT-licensed SVGs", () => {
  const changesSvg = renderChanges({
    title: { input: "Run time against main", sub: "paired A/B samples", tag: "", strong: true },
    headline: "Benchmark changes against main: 1 faster",
    description: "scan/flat/100000: -12.0% faster",
    columns: [{ name: "pyvec", value: "−12.0%", detail: "1 faster", tone: "primary" }],
    groups: [
      {
        title: "SCAN",
        rows: [
          {
            name: { input: "Flat scan", sub: "100,000 Notes", tag: "", strong: false },
            cells: [{ change: -0.12, value: "−12.0%", status: "faster", major: false }],
          },
        ],
      },
    ],
    majorLabel: "20% or more",
  });
  assert.match(changesSvg, /SPDX-License-Identifier: MIT/);
  assert.match(changesSvg, /Flat scan/);

  const trendSvg = renderTrends({
    title: { input: "PR history", sub: "vs main", tag: "", strong: true },
    headline: "PR trend",
    description: "trend across commits",
    columns: [{ name: "pyvec", value: "−8.0%", detail: "2 runs", tone: "primary" }],
    groups: [
      {
        title: "OVERVIEW",
        rows: [
          {
            name: { input: "Geometric mean", sub: "", tag: "", strong: true },
            cells: [{ changes: [0.02, -0.08], value: "−8.0%", major: false }],
            aggregate: true,
          },
        ],
      },
    ],
    minimumSpan: 0.1,
    reference: "main baseline",
    guide: "lower is faster",
  });
  assert.match(trendSvg, /SPDX-License-Identifier: MIT/);
});

test("curves ending together share a label, and only a clipped curve adds the edge legend", () => {
  const chart = (low: number): CurveChart => ({
    title: "t",
    guide: "g",
    x: { low: 1, high: 4, ticks: [{ value: 1, label: "1" }], label: "elements" },
    y: { low, high: 1000, ticks: [{ value: 10, label: "10" }], label: "ns / elem" },
    curves: [
      {
        name: "paged",
        implementation: "pyvec-paged",
        tone: "secondary",
        points: [
          [1, 5],
          [4, 100],
        ],
      },
      {
        name: "std::vector",
        implementation: "std-vector",
        tone: "comparison",
        points: [
          [1, 50],
          [4, 100],
        ],
      },
      {
        name: "PyVec flat",
        implementation: "pyvec-flat",
        tone: "primary",
        points: [
          [1, 20],
          [4, 40],
        ],
      },
    ],
    references: [
      {
        dotted: true,
        label: "∝ n",
        points: [
          [1, 20],
          [4, 40],
        ],
      },
    ],
    legend: [[["primary"], "PyVec flat"]],
  });
  const svg = renderCurves(chart(1));
  assert.ok(svg.includes(">paged, <"));
  assert.ok(svg.includes(">std::vector<"));
  assert.ok(svg.includes(">∝ n<"));
  assert.doesNotMatch(svg, /below the axis/);
  assert.match(renderCurves(chart(10)), /below the axis, value in table/);
});
