// SPDX-License-Identifier: MIT

import * as Plot from "@observablehq/plot";
import { alternateDot, ink, label, textWidth } from "./annotations.ts";
import { implementationAttributes, markAttributes, renderFigure } from "./figure.ts";
import type { Tone } from "./rows.ts";
import { theme } from "./theme.ts";

export interface Axis {
  low: number;
  high: number;
  ticks: { value: number; label: string }[];
  /** Names the quantity at the axis end, such as "elements". */
  label: string;
}
export interface Curve {
  name: string;
  implementation?: string;
  tone: Tone;
  strong?: boolean;
  /** The growth order of the last step, such as "∝ n", shown after the end label. */
  growth?: string;
  /** Increasing x; a y below the axis is drawn as a triangle on its edge. */
  points: [number, number][];
}
export interface CurveChart {
  id?: string;
  title: string;
  guide: string;
  x: Axis;
  y: Axis;
  curves: Curve[];
  /** Dashed or dotted guides that are not measurements. */
  references: { dotted?: boolean; label?: string; points: [number, number][] }[];
  alternateLegend?: string;
  legend: [CurveSwatch[], string][];
  /** A sentence under the legend, for series the axes cannot show. */
  note?: string;
}

export type CurveSwatch = Exclude<Tone, "alternate"> | "alternate" | "dashed" | "dotted" | "edge";

export const CURVE_LABEL_GAP = 14;
export const CURVE_PLOT_HEIGHT = 300;

/** Spread end labels vertically by at least the label height, keeping their order. */
function dodge(targets: number[], low: number, high: number) {
  const order = targets.map((_, index) => index).sort((a, b) => targets[a] - targets[b]);
  const placed = new Array<number>(targets.length);
  let previous = -Infinity;
  for (const index of order) {
    placed[index] = Math.max(targets[index], previous + CURVE_LABEL_GAP);
    previous = placed[index];
  }
  const overflow = Math.max(0, previous - high);
  for (const index of order) placed[index] = Math.max(low, placed[index] - overflow);
  return placed;
}

/** Render measured curves on shared logarithmic axes, each named at its right end. */
export function renderCurves(spec: CurveChart) {
  for (const axis of [spec.x, spec.y])
    if (!(axis.low > 0 && axis.high > axis.low && Number.isFinite(axis.high)))
      throw new Error("A curve chart requires positive, increasing axes");
  if (!spec.curves.length) throw new Error("A curve chart requires curves");
  for (const curve of [...spec.curves, ...spec.references])
    if (
      !curve.points.length ||
      curve.points.some(
        ([x, y], index, points) =>
          !(x > 0 && Number.isFinite(x)) ||
          !(y >= 0 && Number.isFinite(y)) ||
          (index > 0 && x <= points[index - 1][0]),
      )
    )
      throw new Error("Curves require increasing positive x and finite non-negative y");

  const { pad, headerRule } = theme.layout;
  const width = theme.layout.width;
  const yTicksWidth = Math.max(...spec.y.ticks.map((tick) => textWidth(tick.label, 10))) + 12;
  const left = pad + yTicksWidth;
  const top = headerRule + 24;
  const bottom = top + CURVE_PLOT_HEIGHT;
  const scale = (axis: Axis, from: number, to: number) => (value: number) =>
    from +
    ((Math.log(value) - Math.log(axis.low)) / (Math.log(axis.high) - Math.log(axis.low))) *
      (to - from);
  const toY = scale(spec.y, bottom, top);
  const py = (value: number) => (value < spec.y.low ? bottom : Math.max(top, toY(value)));
  const below = (value: number) => value < spec.y.low;
  const clipped = spec.curves.some((curve) => curve.points.some(([, y]) => below(y)));

  const rows: [number, Curve[]][] = [];
  for (const curve of spec.curves.toSorted((a, b) => a.points.at(-1)![1] - b.points.at(-1)![1])) {
    const y = Math.round(py(curve.points.at(-1)![1]));
    const row = rows.find(([at]) => at === y);
    if (row) row[1].push(curve);
    else rows.push([y, [curve]]);
  }
  const separator = ", ";
  const shared = (curves: Curve[]) => curves.every((curve) => curve.growth === curves[0].growth);
  const growthGap = 8;
  const growthWidth = (curve: Curve) =>
    curve.growth ? growthGap + textWidth(curve.growth, 11) : 0;
  const rowWidth = (curves: Curve[]) =>
    textWidth(curves.map((curve) => curve.name).join(separator), 12) +
    (curves.some((curve) => curve.tone === "primary") ? 4 : 0) +
    (shared(curves)
      ? growthWidth(curves[0])
      : curves.reduce((sum, curve) => sum + growthWidth(curve), 0));
  const labelsWidth = Math.max(...rows.map(([, curves]) => rowWidth(curves))) + 28;
  const right = width - pad - labelsWidth;
  const px = scale(spec.x, left, right);

  const noteLines: string[] = [];
  for (const word of spec.note?.split(" ") ?? []) {
    const line = noteLines.at(-1);
    if (line !== undefined && textWidth(`${line} ${word}`, 11) <= width - 2 * pad)
      noteLines[noteLines.length - 1] = `${line} ${word}`;
    else noteLines.push(word);
  }
  const axisY = bottom + 30;
  const legendY = axisY + 34;
  const height = legendY + 18 + noteLines.length * 18;

  const marks: Plot.Markish[] = [
    label(spec.title, pad, 40, { size: theme.font.title, strong: true }),
    label(spec.guide, pad, 60, { size: 11, tone: ink.muted }),
    Plot.ruleY([headerRule], { x1: pad, x2: width - pad, stroke: ink.rule }),
    Plot.ruleY(
      spec.y.ticks.map((tick) => py(tick.value)),
      { x1: left, x2: right, stroke: ink.rule },
    ),
    Plot.ruleX(
      spec.x.ticks.map((tick) => px(tick.value)),
      { y1: top, y2: bottom, stroke: ink.rule },
    ),
    ...spec.y.ticks.map((tick) =>
      label(tick.label, left - 8, py(tick.value) + 4, { size: 10, tone: ink.muted, anchor: "end" }),
    ),
    ...spec.x.ticks.map((tick) =>
      label(tick.label, px(tick.value), bottom + 18, {
        size: 10,
        tone: ink.muted,
        anchor: "middle",
      }),
    ),
    label(spec.x.label, right, axisY + 2, { size: 11, tone: ink.muted, anchor: "end" }),
    label(spec.y.label, left - 8, top - 10, { size: 11, tone: ink.muted }),
  ];

  const depth: Record<Tone, number> = { comparison: 0, secondary: 1, alternate: 1.5, primary: 2 };
  const curves = spec.curves.toSorted((a, b) => depth[a.tone] - depth[b.tone]);
  for (const curve of curves) {
    const points = curve.points.map(([x, y]) => [px(x), py(y)]);
    const attributes = markAttributes(() => implementationAttributes(curve.implementation));
    const focus = curve.tone === "primary";
    const alternate = curve.tone === "alternate";
    marks.push(
      Plot.line(points, {
        stroke: ink[curve.tone],
        strokeWidth: focus ? 3 : 1.5,
        strokeOpacity: focus ? 1 : 0.75,
        strokeLinejoin: "round",
        ...attributes,
      }),
      Plot.dot(
        focus || alternate
          ? curve.points.filter(([, y]) => !below(y)).map(([x, y]) => [px(x), py(y)])
          : [],
        {
          r: 4,
          ...(alternate
            ? alternateDot
            : { fill: ink[curve.tone], stroke: ink.panel, strokeWidth: 1.5 }),
          ...attributes,
        },
      ),
      Plot.dot(
        curve.points.filter(([, y]) => below(y)).map(([x]) => [px(x), bottom]),
        {
          symbol: "triangle",
          rotate: 180,
          r: 4.5,
          ...(alternate ? alternateDot : { fill: ink[curve.tone], stroke: ink.panel }),
          ...attributes,
        },
      ),
    );
  }
  for (const reference of spec.references) {
    const points = reference.points
      .filter(([, y]) => y >= spec.y.low && y <= spec.y.high)
      .map(([x, y]) => [px(x), py(y)]);
    marks.push(
      Plot.line(points, {
        stroke: ink.axis,
        strokeWidth: 1.25,
        strokeDasharray: reference.dotted ? "1 4" : "4 4",
        strokeLinecap: "round",
      }),
    );
    if (reference.label && points.length)
      marks.push(
        label(reference.label, points.at(-1)![0] + 6, points.at(-1)![1] + 4, {
          size: 11,
          tone: ink.muted,
        }),
      );
  }

  const placed = dodge(
    rows.map(([y]) => y),
    top + 4,
    bottom,
  );
  rows.forEach(([y, group], index) => {
    marks.push(
      Plot.line(
        [
          [right + 4, y],
          [right + 14, placed[index]],
          [right + 18, placed[index]],
        ],
        { stroke: ink.axis, strokeWidth: 0.75 },
      ),
    );
    let x = right + 22;
    const growth = (curve: Curve) => {
      if (!curve.growth) return;
      x += growthGap;
      marks.push(label(curve.growth, x, placed[index] + 4, { size: 11, tone: ink.muted }));
      x += textWidth(curve.growth, 11);
    };
    group.forEach((curve, position) => {
      const last = position === group.length - 1;
      const text = curve.name + (last || !shared(group) ? "" : separator);
      marks.push(
        label(text, x, placed[index] + 4, {
          size: 12,
          tone: ink[curve.tone],
          strong: curve.tone === "primary",
          ...markAttributes(() => implementationAttributes(curve.implementation)),
        }),
      );
      x += textWidth(text, 12) + (curve.tone === "primary" ? 2 : 0);
      if (!shared(group)) {
        growth(curve);
        if (!last) {
          marks.push(label(separator, x, placed[index] + 4, { size: 12, tone: ink.muted }));
          x += textWidth(separator, 12);
        }
      }
    });
    if (shared(group)) growth(group[0]);
  });

  const legend: [CurveSwatch[], string][] = [...spec.legend];
  if (spec.alternateLegend && curves.some((curve) => curve.tone === "alternate")) {
    legend.push([["alternate"], spec.alternateLegend]);
  }
  if (clipped) legend.push([["edge"], "below the axis, value in table"]);
  let x = pad;
  for (const [swatches, text] of legend) {
    for (const swatch of swatches) {
      marks.push(
        swatch === "alternate"
          ? Plot.dot([[x + 4, legendY - 4]], { r: 3.5, ...alternateDot })
          : swatch === "edge"
            ? Plot.dot([[x + 4, legendY - 4]], {
                symbol: "triangle",
                rotate: 180,
                r: 4.5,
                fill: ink.muted,
              })
            : swatch === "dashed" || swatch === "dotted"
              ? Plot.line(
                  [
                    [x - 2, legendY - 4],
                    [x + 12, legendY - 4],
                  ],
                  {
                    stroke: ink.axis,
                    strokeWidth: 1.25,
                    strokeDasharray: swatch === "dotted" ? "1 4" : "4 4",
                    strokeLinecap: "round",
                  },
                )
              : Plot.line(
                  [
                    [x - 2, legendY - 4],
                    [x + 12, legendY - 4],
                  ],
                  { stroke: ink[swatch], strokeWidth: 3 },
                ),
      );
      x += swatch === "edge" || swatch === "alternate" ? 10 : 18;
    }
    marks.push(label(text, x + 4, legendY, { size: 11, tone: ink.muted }));
    x += 4 + textWidth(text, 11) + 18;
  }
  noteLines.forEach((line, index) => {
    marks.push(label(line, pad, legendY + 22 + index * 18, { size: 11, tone: ink.muted }));
  });

  return `<!-- SPDX-License-Identifier: MIT -->\n${renderFigure(
    {
      width,
      height,
      id: spec.id,
      title: spec.title,
      description: `${spec.guide}. ${spec.curves
        .map(
          (curve) =>
            `${curve.name}${curve.growth ? ` (${curve.growth})` : ""}: ${curve.points.map(([, y]) => y).join(", ")}`,
        )
        .join("; ")}.${spec.note ? ` ${spec.note}` : ""}`,
    },
    [{ marks }],
  )}\n`;
}
