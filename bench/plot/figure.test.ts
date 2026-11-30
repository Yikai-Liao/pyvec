// SPDX-License-Identifier: MIT

import assert from "node:assert/strict";
import { test } from "node:test";
import { parseHTML } from "linkedom/worker";
import { label } from "./annotations.ts";
import { renderChanges } from "./changes.ts";
import { renderFigure } from "./figure.ts";
import { type RowChart, renderRows } from "./rows.ts";
import { theme } from "./theme.ts";

test("standalone figures keep readable colours without CSS variable support", () => {
  const svg = renderFigure(
    { width: 240, height: 100, title: "Timing", description: "Measured values" },
    [{ marks: [label("Serial", 24, 36)] }],
  );
  const { document } = parseHTML(svg);
  const panel = document.querySelector("g[aria-label='rect']")!;
  const text = document.querySelector("g[aria-label='text']")!;
  const css = [...document.querySelectorAll("style")].map((el) => el.textContent ?? "").join("\n");
  assert.equal(panel.getAttribute("fill"), theme.palette.light.panel);
  assert.equal(panel.getAttribute("stroke"), theme.palette.light.border);
  assert.equal(text.getAttribute("fill"), theme.palette.light.ink);
  assert.ok(panel.classList.contains("figure-fill-panel"));
  assert.ok(panel.classList.contains("figure-stroke-border"));
  assert.ok(text.classList.contains("figure-fill-ink"));
  assert.doesNotMatch(svg, /(?:fill|stroke)="var\(/);

  const mediaDark = /@media \(prefers-color-scheme: dark\)\s*\{((?:[^{}]|\{[^{}]*\})*)\}/.exec(
    css,
  )?.[1];
  assert.ok(mediaDark, "Missing prefers-color-scheme: dark block");
  assert.match(
    mediaDark,
    new RegExp(`\\.figure-fill-panel\\s*\\{\\s*fill:\\s*${theme.palette.dark.panel};`),
  );
  assert.match(
    mediaDark,
    new RegExp(`\\.figure-stroke-border\\s*\\{\\s*stroke:\\s*${theme.palette.dark.border};`),
  );
  assert.match(
    mediaDark,
    new RegExp(`\\.figure-fill-ink\\s*\\{\\s*fill:\\s*${theme.palette.dark.ink};`),
  );

  assert.match(
    css,
    new RegExp(
      `html\\.dark \\.benchmark-figure \\.figure-fill-panel\\s*\\{\\s*fill:\\s*${theme.palette.dark.panel};`,
    ),
  );
  assert.match(
    css,
    new RegExp(
      `html\\.dark \\.benchmark-figure \\.figure-stroke-border\\s*\\{\\s*stroke:\\s*${theme.palette.dark.border};`,
    ),
  );
  assert.match(
    css,
    new RegExp(
      `html\\.dark \\.benchmark-figure \\.figure-fill-ink\\s*\\{\\s*fill:\\s*${theme.palette.dark.ink};`,
    ),
  );
});

function rowChart(value = 2): RowChart {
  return {
    title: "t",
    guide: "g",
    columns: ["Speed"],
    groups: [
      {
        title: "Group",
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

test("row charts explain off-scale triangles and escape C++ angle brackets as valid XML", () => {
  assert.match(renderRows(rowChart(64)), /off-scale, value in table/);
  assert.doesNotMatch(renderRows(rowChart()), /off-scale/);

  const chart = rowChart();
  chart.groups[0].title = "Scan · ref = std::vector<Note>";
  chart.groups[0].rows[0].name.input = "std::vector<Note>";
  chart.columns = ["vs std::vector<Note>"];
  const svg = renderRows(chart);
  assert.match(svg, /<svg /);
  assert.doesNotMatch(svg, /="[^"]*<[^"]*"/);
  assert.match(svg, /std::vector&lt;Note&gt;/);
  assert.match(svg, /STD::VECTOR&lt;NOTE&gt;/);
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

test("change charts support custom direction axis labels and centered zero-change domain", () => {
  const svg = renderChanges({
    title: { input: "Heap memory against main", sub: "counters", tag: "", strong: true },
    headline: "Heap memory changes: 0 higher",
    description: "scan/flat/100000: +0.0%",
    columns: [{ name: "Peak heap", value: "+0.0%", detail: "no alerts", tone: "text" }],
    groups: [
      {
        title: "SCAN",
        rows: [
          {
            name: { input: "Flat scan", sub: "100,000 Notes", tag: "", strong: false },
            cells: [{ change: 0, value: "+0.0%", status: "within", major: false }],
          },
        ],
      },
    ],
    majorLabel: "10% or more",
    axis: ["← less memory", "more memory →"],
  });
  assert.match(svg, /SPDX-License-Identifier: MIT/);
  assert.match(svg, /less memory/);
  assert.match(svg, /more memory/);
});
