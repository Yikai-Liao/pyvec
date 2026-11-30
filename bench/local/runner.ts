// SPDX-License-Identifier: MIT

import { chmod, mkdir, readFile, realpath, writeFile } from "node:fs/promises";
import { arch, cpus, platform, release } from "node:os";
import { basename, dirname, isAbsolute, join, relative, sep } from "node:path";
import { caseSampling } from "../catalog.ts";
import { assertCasesExist, runMemoryPass, runSingleSample } from "../gbench.ts";
import { type PrPlan, resolvePlanCases } from "../plan.ts";
import { command, diagnostic } from "../process.ts";
import {
  type BinaryPair,
  buildRevisionPair,
  fileSha256,
  harnessHash,
  resolveCommit,
  sha256,
  workingTreeDirty,
} from "../workspace.ts";
import {
  type LocalRun,
  type PairedSample,
  type PreparedPair,
  type RevisionPair,
  readPrepared,
  shardCases,
  summarizeLocal,
} from "./model.ts";
import { renderLocalReport } from "./report.ts";

function measurementHost(cpu?: string): LocalRun["host"] {
  return {
    platform: platform(),
    release: release(),
    arch: arch(),
    cpu: cpus()[0]?.model ?? "unknown",
    affinity: cpu ?? "inherited",
    aslr: platform() === "linux" ? "disabled" : "uncontrolled",
  };
}

async function executeMeasuredRun(options: {
  pair: RevisionPair;
  plan: PrPlan;
  binaries: { baseline: BinaryPair; current: BinaryPair };
  out: string;
  cpu?: string;
  shard?: { index: number; count: number };
}) {
  const { pair, plan, binaries, out, cpu, shard } = options;
  await writeFile(join(out, "plan.json"), `${JSON.stringify(plan, null, 2)}\n`);

  const selected = shard ? shardCases(pair.cases, shard.index, shard.count) : pair.cases;
  const run: LocalRun = {
    ...pair,
    plan,
    host: measurementHost(cpu),
    cases: selected,
    sampleCounts: Object.fromEntries(
      selected.map((id) => [id, plan.samples ?? caseSampling(id).samples]),
    ),
    samples: {},
    memory: {},
    ...(shard ? { shard: { ...shard, allCases: pair.cases } } : {}),
  };
  const save = () => writeFile(join(out, "local.json"), `${JSON.stringify(run, null, 2)}\n`);
  await save();

  diagnostic(`Collecting deterministic memory counters for ${run.cases.length} cases`);
  const [baseMem, currMem] = await Promise.all([
    runMemoryPass({ memBinary: binaries.baseline.memory, ids: run.cases }),
    runMemoryPass({ memBinary: binaries.current.memory, ids: run.cases }),
  ]);
  for (const id of run.cases) {
    run.memory[id] = { baseline: baseMem[id], current: currMem[id] };
  }
  await save();

  for (const [caseIndex, id] of run.cases.entries()) {
    const budget = caseSampling(id);
    const count = run.sampleCounts[id];
    const warmupSeconds = plan.warmup_seconds ?? budget.warmup_seconds;
    const minTimeSeconds = plan.min_time_seconds ?? budget.min_time_seconds;
    diagnostic(
      `[${caseIndex + 1}/${run.cases.length}] Sampling ${id} (${count} AB/BA pairs${cpu ? `, CPU ${cpu}` : ""})`,
    );
    const pairs: PairedSample[] = [];
    for (let i = 0; i < count; i++) {
      const order: readonly ("baseline" | "current")[] =
        i % 2 === 0 ? ["baseline", "current"] : ["current", "baseline"];
      const pairSample: PairedSample = { baseline: 0, current: 0 };
      for (const role of order) {
        const result = await runSingleSample({
          binary: binaries[role].timing,
          id,
          warmupSeconds,
          minTimeSeconds,
          cpu,
        });
        pairSample[role] = result.realTimeNs;
      }
      pairs.push(pairSample);
    }
    run.samples[id] = pairs;
    await save();
  }

  summarizeLocal(run);
  return renderLocalReport(out, run);
}

export interface CompareLocalOptions {
  root: string;
  baseline: string;
  plan: PrPlan;
  out: string;
  cpu?: string;
  shard?: { index: number; count: number };
  prepareOnly?: boolean;
}

/** Build baseline and current revisions, then either freeze them or run paired samples + memory. */
export async function compareLocal(options: CompareLocalOptions) {
  const { root, out } = options;
  if (options.prepareOnly && options.shard)
    throw new Error("Preparation requires a complete revision pair without --shard");
  if (platform() === "linux") await command("setarch", ["-R", "true"]);

  const baseline = await resolveCommit(root, options.baseline);
  const head = await command("git", ["rev-parse", "HEAD"], { cwd: root, capture: true });
  const dirty = await workingTreeDirty(root);
  await mkdir(out, { recursive: false });

  const built = await buildRevisionPair({ root, baseline, outDir: out });
  const cases = await assertCasesExist(
    [
      built.binaries.baseline.timing,
      built.binaries.baseline.memory,
      built.binaries.current.timing,
      built.binaries.current.memory,
    ],
    resolvePlanCases(options.plan),
  );

  const pair: RevisionPair = {
    schema: 1,
    protocol: "paired-gbench-v1",
    baseline,
    head,
    dirty,
    source: built.source,
    binaries: built.hashes,
    binaryPaths: built.binaryPaths,
    builds: built.builds,
    cases,
  };

  if (options.prepareOnly) {
    const prepared: PreparedPair = { ...pair, kind: "prepared-revisions", plan: options.plan };
    await writeFile(join(out, "prepared.json"), `${JSON.stringify(prepared, null, 2)}\n`);
    return { kind: "prepared-revisions", cases: cases.length, baseline, head };
  }

  return executeMeasuredRun({
    pair,
    plan: options.plan,
    binaries: built.binaries,
    out,
    cpu: options.cpu,
    shard: options.shard,
  });
}

/** Measure a frozen prepared pair without compiling. */
export async function comparePrepared(options: {
  root: string;
  prepared: string;
  out: string;
  cpu?: string;
  shard?: { index: number; count: number };
}) {
  const { root, prepared, out } = options;
  const { kind: _kind, plan, ...pair } = await readPrepared(prepared);
  if (platform() === "linux") await command("setarch", ["-R", "true"]);

  const currentCatalogHash = await fileSha256(join(root, "bench/catalog.toml"));
  if (
    pair.source.harness !== (await harnessHash(root)) ||
    pair.source.catalog !== currentCatalogHash
  )
    throw new Error("Prepared pair requires its original harness and catalog");

  const preparedRoot = await realpath(prepared);
  await mkdir(out, { recursive: false });

  const binaries: { baseline: BinaryPair; current: BinaryPair } = {
    baseline: { timing: "", memory: "" },
    current: { timing: "", memory: "" },
  };
  for (const role of ["baseline", "current"] as const) {
    for (const kind of ["timing", "memory"] as const) {
      const relPath = pair.binaryPaths[role][kind];
      if (
        typeof relPath !== "string" ||
        !relPath ||
        isAbsolute(relPath) ||
        relPath.split(/[\\/]/).includes("..")
      )
        throw new Error("Prepared executable path must stay inside its directory");
      const input = await realpath(join(preparedRoot, relPath));
      const within = relative(preparedRoot, input);
      if (within.split(sep)[0] === ".." || isAbsolute(within))
        throw new Error("Prepared executable path escapes its directory");
      const bytes = await readFile(input);
      if (sha256(bytes) !== pair.binaries[role][kind])
        throw new Error("Prepared executable hash differs from build provenance");
      binaries[role][kind] = join(out, relPath);
      await mkdir(dirname(binaries[role][kind]), { recursive: true });
      await writeFile(binaries[role][kind], bytes);
      await chmod(binaries[role][kind], 0o755);
    }
  }
  if (
    basename(binaries.baseline.timing) !== basename(binaries.current.timing) ||
    basename(binaries.baseline.memory) !== basename(binaries.current.memory)
  )
    throw new Error("Prepared executables must have identical basenames");

  await assertCasesExist(
    [
      binaries.baseline.timing,
      binaries.baseline.memory,
      binaries.current.timing,
      binaries.current.memory,
    ],
    pair.cases,
  );

  return executeMeasuredRun({
    pair,
    plan,
    binaries,
    out,
    cpu: options.cpu,
    shard: options.shard,
  });
}
