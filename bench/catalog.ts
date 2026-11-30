// SPDX-License-Identifier: MIT

import { readFileSync } from "node:fs";
import { dirname, join } from "node:path";
import { fileURLToPath } from "node:url";
import { parse } from "smol-toml";
import { z } from "zod";
import type { NameCell } from "./plot/layout.ts";
import type { Tone } from "./plot/rows.ts";

const samplingBudgetSchema = z.object({
  samples: z.number().int().min(10),
  warmup_seconds: z.number().positive(),
  min_time_seconds: z.number().positive(),
});

const groupSchema = z.object({
  id: z.string().min(1),
  title: z.string().min(1),
  order: z.number().int().nonnegative(),
  description: z.string().min(1),
});

const caseSchema = z.object({
  id: z.string().min(1),
  group: z.string().min(1),
  label: z.string().min(1),
  detail: z.string().min(1),
  budget: z.enum(["fast", "medium", "slow"]),
});

const implementationSchema = z.object({
  id: z.string().min(1),
  label: z.string().min(1),
  detail: z.string().min(1),
  tone: z.enum(["primary", "secondary", "comparison", "alternate"] as const satisfies Tone[]),
});

const workloadSchema = z.object({
  id: z.string().min(1),
  title: z.string().min(1),
  guide: z.string().min(1),
  reference: z.string().min(1),
  reference_label: z.string().min(1),
  primary: z.string().min(1),
  lengths: z.array(z.number().int().positive()).min(1),
  headline_n: z.number().int().positive(),
  implementations: z.array(z.string().min(1)).min(2),
});

const catalogSchema = z.object({
  schema: z.literal(1),
  sampling: z.object({
    fast: samplingBudgetSchema,
    medium: samplingBudgetSchema,
    slow: samplingBudgetSchema,
  }),
  groups: z.array(groupSchema).min(1),
  cases: z.array(caseSchema).min(1),
  implementations: z.array(implementationSchema).min(1),
  workloads: z.array(workloadSchema).min(1),
});

export type Catalog = z.infer<typeof catalogSchema>;
export type CaseEntry = z.infer<typeof caseSchema>;
export type GroupEntry = z.infer<typeof groupSchema>;
export type ImplementationEntry = z.infer<typeof implementationSchema>;
export type WorkloadEntry = z.infer<typeof workloadSchema>;
export type SamplingBudget = z.infer<typeof samplingBudgetSchema>;

const CATALOG_PATH = join(dirname(fileURLToPath(import.meta.url)), "catalog.toml");
export const catalogRaw = readFileSync(CATALOG_PATH, "utf8");
export const catalog: Catalog = catalogSchema.parse(parse(catalogRaw));

const groupsById = new Map(catalog.groups.map((g) => [g.id, g]));
const casesById = new Map(catalog.cases.map((c) => [c.id, c]));
const implsById = new Map(catalog.implementations.map((i) => [i.id, i]));
const workloadsById = new Map(catalog.workloads.map((w) => [w.id, w]));

// Cross-reference validation at load time.
for (const entry of catalog.cases) {
  if (!groupsById.has(entry.group))
    throw new Error(`Case ${entry.id} references unknown group ${entry.group}`);
}
for (const workload of catalog.workloads) {
  if (!workload.lengths.includes(workload.headline_n))
    throw new Error(`Workload ${workload.id} headline_n must appear in lengths`);
  for (const impl of [workload.reference, workload.primary, ...workload.implementations]) {
    if (!implsById.has(impl))
      throw new Error(`Workload ${workload.id} references unknown implementation ${impl}`);
  }
}

export function caseEntry(id: string): CaseEntry {
  const entry = casesById.get(id);
  if (!entry) throw new Error(`Unknown benchmark case in catalog: ${id}`);
  return entry;
}

export function groupEntry(id: string): GroupEntry {
  const entry = groupsById.get(id);
  if (!entry) throw new Error(`Unknown benchmark group in catalog: ${id}`);
  return entry;
}

export function implementationEntry(id: string): ImplementationEntry {
  const entry = implsById.get(id);
  if (!entry) throw new Error(`Unknown implementation in catalog: ${id}`);
  return entry;
}

export function workloadEntry(id: string): WorkloadEntry {
  const entry = workloadsById.get(id);
  if (!entry) throw new Error(`Unknown baseline workload in catalog: ${id}`);
  return entry;
}

export function caseSection(id: string) {
  const entry = casesById.get(id);
  if (!entry) return { title: "OTHER", order: 999 };
  const group = groupEntry(entry.group);
  return { title: group.title, order: group.order };
}

export function caseName(id: string): NameCell {
  const entry = casesById.get(id);
  if (!entry) return { input: id, sub: "", tag: "" };
  return { input: entry.label, sub: entry.detail, tag: "" };
}

export function caseLabel(id: string): string {
  const entry = casesById.get(id);
  return entry ? `${entry.label} (${entry.detail})` : id;
}

export function caseSampling(id: string): SamplingBudget {
  const entry = casesById.get(id);
  return catalog.sampling[entry?.budget ?? "medium"];
}

export function baselineCaseId(workload: string, impl: string, n: number) {
  return `baseline/${workload}/${impl}/${n}`;
}

export function baselineWorkloadCases(workloadId: string): string[] {
  const w = workloadEntry(workloadId);
  const out: string[] = [];
  for (const n of w.lengths) {
    for (const impl of w.implementations) {
      out.push(baselineCaseId(w.id, impl, n));
    }
  }
  return out;
}
