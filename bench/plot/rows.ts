// SPDX-License-Identifier: MIT

import * as Plot from "@observablehq/plot";
import { alternateDot, ink, label, rowName, textWidth } from "./annotations.ts";
import { renderFigure } from "./figure.ts";
import { type NameCell, nameWidth } from "./layout.ts";
import { theme } from "./theme.ts";

export type Tone = "primary" | "secondary" | "comparison" | "alternate";
export interface Mark {
  value: number;
  tone: Tone;
}
export interface PlotRow {
  name: NameCell;
  marks: Mark[];
  span?: [number, number];
  cells: string[];
  strong?: boolean;
  lead?: boolean;
}
export type Swatch = Tone | "edge";
export interface RowChart {
  id?: string;
  title: string;
  guide: string;
  columns: string[];
  groups: { title: string; rows: PlotRow[] }[];
  scale: {
    low: number;
    high: number;
    ticks: { value: number; label: string }[];
    origin?: number;
    clamp: boolean;
  };
  legend: [Swatch[], string][];
  axis: [string, string];
}

const tickSize = theme.font.tiny;
const radius = (mark: Mark) => (mark.tone === "primary" ? 6 : 4);

function referenceOnSeparateLine(scale: RowChart["scale"], x: Plot.ScaleOptions, width: number) {
  const reference = scale.ticks.find((tick) => tick.value === scale.origin && tick.label);
  if (!reference) return;
  const position = Plot.scale({ x }).apply;
  const halfWidth = (text: string) => textWidth(text, tickSize) * 0.55 + 2;
  const centre = position(reference.value);
  const half = halfWidth(reference.label);
  const collides =
    centre - half < theme.layout.pad ||
    centre + half > width - theme.layout.pad ||
    scale.ticks.some(
      (tick) =>
        tick !== reference &&
        tick.label &&
        Math.abs(position(tick.value) - centre) < half + halfWidth(tick.label),
    );
  if (!collides) return;
  const available = width - 2 * theme.layout.pad;
  const inset = theme.layout.pad + Math.min(half, available / 2);
  return {
    text: reference.label,
    x: Math.min(width - inset, Math.max(inset, centre)),
    lineWidth: (available - 4) / (tickSize * 1.1),
  };
}

/** Render named rows with a shared logarithmic axis and aligned right-hand value columns. */
export function renderRows(spec: RowChart) {
  if (
    !Number.isFinite(spec.scale.low) ||
    !Number.isFinite(spec.scale.high) ||
    !(spec.scale.low > 0 && spec.scale.high > spec.scale.low)
  )
    throw new Error("A row chart requires a positive, increasing scale");
  const outside = (v: number) => spec.scale.clamp && (v < spec.scale.low || v > spec.scale.high);
  const groups = spec.groups.filter((g) => g.rows.length);
  const rows = groups.flatMap((g) => g.rows);
  if (!rows.length || !spec.columns.length)
    throw new Error("A row chart requires rows and value columns");

  const { pad, headerRule } = theme.layout;
  const top = headerRule + 14;
  const rowHeight = rows.some((r) => r.name.sub) ? theme.layout.row : theme.layout.singleRow;
  const columnWidths = spec.columns.map((heading, index) =>
    Math.max(
      textWidth(heading, 11) * 1.3,
      ...rows.map((row) => textWidth(row.cells[index], 12) * 1.05),
    ),
  );
  const valuesWidth = columnWidths.reduce((sum, w) => sum + w, 0) + (columnWidths.length - 1) * 20;
  const namesWidth = Math.ceil(nameWidth(rows.map((row) => row.name)));
  const width = Math.max(theme.layout.width, 2 * pad + namesWidth + 28 + 160 + 24 + valuesWidth);
  const columns = columnWidths.map((_, index) =>
    columnWidths.slice(index + 1).reduce((r, v) => r - v - 20, width - pad),
  );
  const left = pad + namesWidth + 28;
  const right = columns[0] - columnWidths[0] - 24;

  let y = top;
  const layout = groups.map((group, index) => {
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
  const axisY = bottom + 18;
  const x: Plot.ScaleOptions = {
    type: "log",
    base: 2,
    domain: [spec.scale.low, spec.scale.high],
    range: [left + 10, right - 10],
    clamp: spec.scale.clamp,
    nice: false,
  };
  const separateReference = referenceOnSeparateLine(spec.scale, x, width);
  const directionY = axisY + (separateReference ? 32 : 16);
  const legendY = directionY + 18;
  const height = legendY + 18;

  const annotations: Plot.Markish[] = [
    label(spec.title, pad, 40, { size: theme.font.title, strong: true }),
    label(spec.guide, pad, 60, { size: 11, tone: ink.muted }),
    Plot.ruleY([headerRule], { x1: pad, x2: width - pad, stroke: ink.rule }),
    label(spec.axis[0], left, directionY, { size: 11, tone: ink.muted }),
    label(spec.axis[1], right, directionY, { size: 11, tone: ink.muted, anchor: "end" }),
    ...spec.columns.map((heading, index) =>
      label(heading.toUpperCase(), columns[index], layout[0].titleY, {
        size: 10.5,
        tone: ink.muted,
        caps: true,
        anchor: "end",
      }),
    ),
  ];
  if (separateReference) {
    annotations.push(
      Plot.text([separateReference], {
        x: "x",
        y: axisY + 16,
        text: "text",
        lineAnchor: "bottom",
        fontSize: tickSize,
        fill: ink.text,
        lineWidth: separateReference.lineWidth,
        textOverflow: "ellipsis-end",
      }),
    );
  }

  const layers: Plot.PlotOptions[] = [
    {
      x,
      marks: [
        Plot.ruleX(spec.scale.ticks, {
          x: "value",
          y1: top,
          y2: bottom,
          stroke: (tick: { value: number }) =>
            tick.value === spec.scale.origin ? ink.axis : ink.rule,
        }),
        Plot.axisX(
          separateReference
            ? spec.scale.ticks.filter((tick) => tick.value !== spec.scale.origin)
            : spec.scale.ticks,
          {
            x: "value",
            text: "label",
            y: bottom,
            tickSize: 0,
            tickPadding: 11,
            fontSize: tickSize,
            label: null,
            fill: (tick: { value: number }) =>
              tick.value === spec.scale.origin ? ink.text : ink.muted,
          },
        ),
      ],
    },
  ];

  for (const group of layout) {
    annotations.push(
      label(group.title.toUpperCase(), pad, group.titleY, {
        size: 10.5,
        tone: ink.muted,
        caps: true,
      }),
    );
    for (const { row, cy } of group.placed) {
      annotations.push(...rowName(row.name, cy));
      row.cells.forEach((cell, index) => {
        annotations.push(
          label(cell, columns[index], cy + 4, {
            size: 12,
            tone:
              row.lead && index === row.cells.length - 1
                ? ink.primary
                : row.strong
                  ? ink.text
                  : ink.muted,
            strong: !!row.strong && index === row.cells.length - 1,
            anchor: "end",
          }),
        );
      });
      if (row.span) {
        layers.push({
          x,
          marks: [
            Plot.ruleY([cy], {
              x1: row.span[0],
              x2: row.span[1],
              stroke: ink[row.marks[0].tone],
              strokeWidth: 2,
              strokeLinecap: "round",
            }),
          ],
        });
      }
      for (const mark of row.marks) {
        const dot = {
          x: "value",
          y: cy,
          r: radius(mark),
          fill: ink[mark.tone],
          stroke: ink.panel,
          strokeWidth: 2,
          ...(mark.tone === "alternate" ? alternateDot : {}),
        };
        layers.push({
          x,
          marks: [
            outside(mark.value)
              ? Plot.dot([mark], {
                  ...dot,
                  symbol: "triangle",
                  rotate: mark.value < spec.scale.low ? 270 : 90,
                  r: 4.5,
                })
              : Plot.dot([mark], dot),
          ],
        });
      }
    }
  }

  const clipped = rows.some((row) => row.marks.some((mark) => outside(mark.value)));
  const legend: [Swatch[], string][] = [
    ...spec.legend,
    ...(clipped ? [[["edge"], "off-scale, value in table"] as [Swatch[], string]] : []),
  ];
  let lx = pad;
  for (const [swatches, text] of legend) {
    for (const swatch of swatches) {
      annotations.push(
        swatch === "alternate"
          ? Plot.dot([[lx + 4, legendY - 4]], { r: 3.5, ...alternateDot })
          : swatch === "edge"
            ? Plot.dot([[lx + 4, legendY - 4]], {
                symbol: "triangle",
                rotate: 90,
                r: 4.5,
                fill: ink.muted,
              })
            : Plot.dot([[lx + 4, legendY - 4]], { r: 4, fill: ink[swatch] }),
      );
      lx += 10;
    }
    annotations.push(label(text, lx + 4, legendY, { size: 11, tone: ink.muted }));
    lx += 4 + textWidth(text, 11) + 18;
  }

  layers.push({ marks: annotations });
  return `<!-- SPDX-License-Identifier: MIT -->\n${renderFigure(
    {
      width,
      height,
      id: spec.id,
      title: spec.title,
      description: `${spec.guide}. ${rows.map((r) => `${r.name.input}: ${r.cells.join(", ")}`).join("; ")}`,
    },
    layers,
  )}\n`;
}
