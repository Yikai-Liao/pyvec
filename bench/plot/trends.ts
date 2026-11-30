// SPDX-License-Identifier: MIT

import * as Plot from "@observablehq/plot";
import { ink, label, rowName } from "./annotations.ts";
import { renderFigure } from "./figure.ts";
import { matrixLayout, type NameCell, nameWidth } from "./layout.ts";
import { type Headline, matrixHeader } from "./matrix.ts";
import { theme } from "./theme.ts";

export interface TrendCell {
  /** One entry per shared run. Null breaks the line; undefined skips the slot. */
  changes: (number | null | undefined)[];
  value: string;
  major: boolean;
}
export interface TrendRow {
  name: NameCell;
  cells: (TrendCell | null)[];
  aggregate: boolean;
  href?: string;
}
export interface TrendChart {
  id?: string;
  minimumWidth?: number;
  positions?: number[];
  title: NameCell;
  headline: string;
  description: string;
  columns: Headline[];
  groups: { title: string; rows: TrendRow[] }[];
  minimumSpan: number;
  reference: string;
  guide: string;
}
const color = (value: number) => (value < 0 ? ink.primary : value > 0 ? ink.secondary : ink.axis);
const present = (values: TrendCell["changes"]) =>
  values.filter((value) => typeof value === "number");

/** Render grouped small-multiple histories with a shared vertical scale per row. */
export function renderTrends(spec: TrendChart) {
  const rows = spec.groups.flatMap((group) => group.rows);
  if (!rows.length || !spec.columns.length)
    throw new Error("A trend chart requires rows and columns");
  if (
    !Number.isFinite(spec.minimumSpan) ||
    spec.minimumSpan <= 0 ||
    rows.some(
      (row) =>
        row.cells.length !== spec.columns.length ||
        row.cells.some(
          (cell) =>
            cell &&
            (!present(cell.changes).length ||
              present(cell.changes).some((value) => !Number.isFinite(value))),
        ),
    )
  )
    throw new Error(
      "Trend rows require matching cells, finite histories and a positive minimum span",
    );
  if (
    spec.positions &&
    (!spec.positions.length ||
      spec.positions.some(
        (x, index, xs) => !Number.isFinite(x) || (index > 0 && x < xs[index - 1]),
      ) ||
      rows.some((row) =>
        row.cells.some((cell) => cell && cell.changes.length !== spec.positions!.length),
      ))
  )
    throw new Error("Trend positions must be finite, ordered and match every history");
  const { W: width, cols } = matrixLayout(
    spec.columns.length,
    nameWidth([spec.title, ...rows.map((row) => row.name)]),
    spec.minimumWidth,
  );
  const { pad, headerRule } = theme.layout;
  const rowHeight = 46;
  let y = headerRule + 14;
  const groups = spec.groups.map((group, index) => {
    y += index ? 10 : 0;
    const titleY = y + 12;
    y += 22;
    const placed = group.rows.map((row) => {
      const cy = y + rowHeight / 2;
      y += rowHeight;
      return { row, cy };
    });
    return { title: group.title, titleY, placed };
  });
  const bottom = y + 4;
  const height = bottom + 52;
  const annotations: Plot.Markish[] = [
    label(spec.title.input, pad, 36, { strong: true }),
    label(spec.title.sub, pad, 51, { size: 11, tone: ink.muted }),
    Plot.ruleY([headerRule], { x1: pad, x2: width - pad, stroke: ink.rule }),
    ...spec.columns.flatMap((column, index) => matrixHeader(column, cols[index].left)),
  ];
  const layers: Plot.PlotOptions[] = [];
  const links: { x1: number; x2: number; y1: number; y2: number; href: string; title: string }[] =
    [];
  for (const [index, group] of groups.entries()) {
    if (index)
      annotations.push(
        Plot.ruleY([group.titleY - 18], { x1: pad, x2: width - pad, stroke: ink.rule }),
      );
    annotations.push(
      label(group.title, pad, group.titleY, { size: 10.5, caps: true, tone: ink.muted }),
    );
    for (const { row, cy } of group.placed) {
      annotations.push(...rowName(row.name, cy));
      if (row.href)
        links.push({
          x1: pad / 2,
          x2: width - pad / 2,
          y1: cy - rowHeight / 2,
          y2: cy + rowHeight / 2,
          href: row.href,
          title: [row.name.input, row.name.sub, row.name.tag].filter(Boolean).join(" · "),
        });
      const values = row.cells.flatMap((cell) => present(cell?.changes ?? []));
      const low = Math.min(0, ...values);
      const high = Math.max(0, ...values);
      const span = Math.max(high - low, spec.minimumSpan);
      const mid = (low + high) / 2;
      const yScale: Plot.ScaleOptions = {
        type: "linear",
        domain: [mid - span / 2, mid + span / 2],
        range: [cy + 15, cy - 9],
        nice: false,
      };
      const baseline = Number(Plot.scale({ y: yScale }).apply(0));
      row.cells.forEach((cell, columnIndex) => {
        const column = cols[columnIndex];
        annotations.push(
          label(cell?.value ?? "—", column.right, cy + 4, {
            size: cell ? 12 : 11,
            tone: cell ? ink.text : ink.muted,
            strong: !!cell && (row.aggregate || cell.major),
            anchor: "end",
          }),
        );
        if (!cell) return;
        const last = cell.changes.length - 1;
        const first = cell.changes.findIndex((value) => typeof value === "number");
        const latest = cell.changes.findLastIndex((value) => typeof value === "number");
        const left = column.left + 6;
        const right = column.plotR - 8;
        const xs = spec.positions ?? cell.changes.map((_, run) => run);
        const lowX = xs[0];
        const highX = xs[last];
        const domain =
          lowX === highX ? (spec.positions ? [lowX - 1, highX + 1] : [-1, 0]) : [lowX, highX];
        const xScale: Plot.ScaleOptions = {
          type: "linear",
          domain,
          range: [left, right],
          nice: false,
        };
        const points = cell.changes.map((value, run) => ({ value, run: xs[run] }));
        const linePoints = points.filter(({ value }) => value !== undefined);
        layers.push({
          x: xScale,
          y: yScale,
          marks: [
            Plot.ruleY([0], {
              x1: domain[0],
              x2: domain[1],
              stroke: ink.axis,
              strokeDasharray: "3 3",
            }),
          ],
        });
        const line = (stroke: string) =>
          Plot.line(linePoints, {
            x: "run",
            y: "value",
            stroke,
            strokeWidth: 2,
            strokeLinecap: "round",
            clip: "frame",
          });
        if (present(cell.changes).every((value) => value === 0)) {
          layers.push({
            x: xScale,
            y: yScale,
            marginLeft: left,
            marginRight: width - right,
            marginTop: cy - 12,
            marginBottom: height - cy - 18,
            marks: [line(ink.axis)],
          });
        } else {
          layers.push(
            {
              x: xScale,
              y: yScale,
              marginLeft: left,
              marginRight: width - right,
              marginTop: baseline,
              marginBottom: height - cy - 18,
              marks: [line(ink.primary)],
            },
            {
              x: xScale,
              y: yScale,
              marginLeft: left,
              marginRight: width - right,
              marginTop: cy - 12,
              marginBottom: height - baseline,
              marks: [line(ink.secondary)],
            },
          );
        }
        const start = cell.changes[first]!;
        const end = cell.changes[latest]!;
        layers.push({
          x: xScale,
          y: yScale,
          marks: [
            ...(latest > first
              ? [
                  Plot.dot([points[first]], {
                    x: "run",
                    y: "value",
                    r: 2.5,
                    fill: color(start),
                    stroke: ink.panel,
                    strokeWidth: 1.5,
                  }),
                ]
              : []),
            Plot.dot([points[latest]], {
              x: "run",
              y: "value",
              r: cell.major ? 5.5 : 4,
              fill: color(end),
              stroke: ink.panel,
              strokeWidth: 2,
            }),
          ],
        });
      });
    }
  }
  const legendY = bottom + 30;
  annotations.push(
    Plot.ruleY([legendY - 4], { x1: pad, x2: pad + 14, stroke: ink.axis, strokeDasharray: "3 3" }),
    label(spec.reference, pad + 20, legendY, { size: 11, tone: ink.muted }),
    label(spec.guide, width - pad, legendY, { size: 11, tone: ink.muted, anchor: "end" }),
  );
  layers.push({ marks: annotations });
  if (links.length)
    layers.push({
      marks: [
        Plot.rect(links, {
          x1: "x1",
          x2: "x2",
          y1: "y1",
          y2: "y2",
          href: "href",
          title: "title",
          rx: 6,
          inset: 0,
          fill: "transparent",
          className: "trend-row-link",
        }),
      ],
    });
  return `<!-- SPDX-License-Identifier: MIT -->\n${renderFigure(
    { width, height, id: spec.id, title: spec.headline, description: spec.description },
    layers,
  )}\n`;
}
