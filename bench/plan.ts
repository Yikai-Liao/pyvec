// SPDX-License-Identifier: MIT

import { readFile } from "node:fs/promises";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { parse } from "smol-toml";
import { z } from "zod";
import { baselineWorkloadCases, caseEntry, catalog, groupEntry, workloadEntry } from "./catalog.ts";

const prPlanSchema = z.object({
  schema: z.literal(1),
  kind: z.literal("pr"),
  cases: z.array(z.string().min(1)).optional(),
  groups: z.array(z.string().min(1)).optional(),
  samples: z.number().int().min(10).optional(),
  warmup_seconds: z.number().positive().optional(),
  min_time_seconds: z.number().positive().optional(),
});

const baselinePlanSchema = z.object({
  schema: z.literal(1),
  kind: z.literal("baseline"),
  workloads: z.array(z.string().min(1)).min(1),
  repetitions: z.number().int().min(3).default(9),
  warmup_seconds: z.number().positive().default(0.03),
  min_time_seconds: z.number().positive().default(0.02),
});

export const planSchema = z.discriminatedUnion("kind", [prPlanSchema, baselinePlanSchema]);
export type Plan = z.infer<typeof planSchema>;
export type PrPlan = z.infer<typeof prPlanSchema>;
export type BaselinePlan = z.infer<typeof baselinePlanSchema>;

const PLANS_DIR = join(dirname(fileURLToPath(import.meta.url)), "plans");

export interface PlanOverrides {
  groups?: string[];
  cases?: string[];
  filter?: string;
  samples?: number;
  workloads?: string[];
  repetitions?: number;
}

export function parsePlan(raw: unknown): Plan {
  const plan = planSchema.parse(raw);
  if (plan.kind === "pr") {
    if (!plan.cases?.length && !plan.groups?.length)
      throw new Error("A PR plan must specify either cases or groups");
    for (const id of plan.cases ?? []) caseEntry(id);
    for (const group of plan.groups ?? []) groupEntry(group);
  } else {
    for (const workload of plan.workloads) workloadEntry(workload);
  }
  return plan;
}

export async function loadPlan(nameOrFile: string, overrides: PlanOverrides = {}): Promise<Plan> {
  const isPreset = /^[a-z0-9-]+$/.test(nameOrFile);
  const path = isPreset ? join(PLANS_DIR, `${nameOrFile}.toml`) : resolve(nameOrFile);
  const text = await readFile(path, "utf8");
  const parsed = path.endsWith(".json") ? JSON.parse(text) : parse(text);
  const base = parsePlan(parsed);
  if (base.kind === "pr") {
    const merged: PrPlan = {
      ...base,
      ...(overrides.groups ? { groups: overrides.groups, cases: undefined } : {}),
      ...(overrides.cases ? { cases: overrides.cases, groups: undefined } : {}),
      ...(overrides.samples !== undefined ? { samples: overrides.samples } : {}),
    };
    const validated = parsePlan(merged) as PrPlan;
    if (overrides.filter) {
      const re = new RegExp(overrides.filter);
      const filtered = resolvePlanCases(validated).filter((id) => re.test(id));
      if (!filtered.length)
        throw new Error(`No cases matched filter /${overrides.filter}/ in plan ${nameOrFile}`);
      return { ...validated, cases: filtered, groups: undefined };
    }
    return validated;
  }
  const merged: BaselinePlan = {
    ...base,
    ...(overrides.workloads ? { workloads: overrides.workloads } : {}),
    ...(overrides.repetitions !== undefined ? { repetitions: overrides.repetitions } : {}),
  };
  return parsePlan(merged);
}

/** Expand a validated plan into deterministic, deduplicated case IDs. */
export function resolvePlanCases(plan: Plan): string[] {
  if (plan.kind === "baseline") {
    return [...new Set(plan.workloads.flatMap((id) => baselineWorkloadCases(id)))];
  }
  if (plan.cases?.length) return [...new Set(plan.cases)];
  const allowedGroups = new Set(plan.groups ?? []);
  return catalog.cases.filter((c) => allowedGroups.has(c.group)).map((c) => c.id);
}
