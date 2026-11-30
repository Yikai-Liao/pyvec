// SPDX-License-Identifier: MIT

import { mkdir, writeFile } from "node:fs/promises";
import { arch, cpus, platform, release } from "node:os";
import { join } from "node:path";
import {
  assertCasesExist,
  type GBenchOutput,
  type MemoryObservation,
  runBenchmarkBatch,
  runMemoryPass,
} from "../gbench.ts";
import { type BaselinePlan, resolvePlanCases } from "../plan.ts";
import { command, diagnostic } from "../process.ts";
import { type BuildProvenance, buildCurrentBinaries, workingTreeDirty } from "../workspace.ts";
import { renderBaselineReport } from "./report.ts";

export interface BaselineRun {
  schema: 1;
  kind: "baselines";
  head: string;
  dirty: boolean;
  plan: BaselinePlan;
  build: BuildProvenance;
  host: {
    platform: string;
    release: string;
    arch: string;
    cpu: string;
    affinity: string;
    aslr: "disabled" | "uncontrolled";
  };
  gbenchContext: GBenchOutput["context"];
  cases: string[];
  samplesNs: Record<string, number[]>;
  memory: Record<string, MemoryObservation>;
}

/** Build and run container baseline comparisons (timing + deterministic heap memory). */
export async function runBaselines(options: {
  root: string;
  plan: BaselinePlan;
  out: string;
  cpu?: string;
}) {
  const { root, plan, out, cpu } = options;
  if (platform() === "linux") await command("setarch", ["-R", "true"]);

  const head = await command("git", ["rev-parse", "HEAD"], { cwd: root, capture: true });
  const dirty = await workingTreeDirty(root);
  await mkdir(out, { recursive: false });

  const built = await buildCurrentBinaries(root, out);
  const cases = await assertCasesExist(
    [built.binaries.timing, built.binaries.memory],
    resolvePlanCases(plan),
  );

  diagnostic(`Collecting deterministic memory counters for ${cases.length} baseline cases`);
  const memory = await runMemoryPass({ memBinary: built.binaries.memory, ids: cases });

  diagnostic(
    `Timing ${cases.length} baseline cases (${plan.repetitions} repetitions each${cpu ? `, CPU ${cpu}` : ""})`,
  );
  const timing = await runBenchmarkBatch({
    binary: built.binaries.timing,
    ids: cases,
    repetitions: plan.repetitions,
    warmupSeconds: plan.warmup_seconds,
    minTimeSeconds: plan.min_time_seconds,
    cpu,
  });

  const run: BaselineRun = {
    schema: 1,
    kind: "baselines",
    head,
    dirty,
    plan,
    build: built.provenance,
    host: {
      platform: platform(),
      release: release(),
      arch: arch(),
      cpu: cpus()[0]?.model ?? "unknown",
      affinity: cpu ?? "inherited",
      aslr: platform() === "linux" ? "disabled" : "uncontrolled",
    },
    gbenchContext: timing.context,
    cases,
    samplesNs: timing.samples,
    memory,
  };

  await writeFile(join(out, "baselines.json"), `${JSON.stringify(run, null, 2)}\n`);
  return renderBaselineReport(out, run);
}
