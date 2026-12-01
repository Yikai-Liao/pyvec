// SPDX-License-Identifier: MIT

import { chmod, mkdir, readFile, realpath, writeFile } from "node:fs/promises";
import { arch, cpus, platform, release } from "node:os";
import { basename, dirname, isAbsolute, join, relative, sep } from "node:path";
import { caseSampling, resolveBaselineCases, STD_VECTOR_REFS, WORKLOADS } from "./catalog.ts";
import { assertCasesExist, runBenchmarkBatch, runMemoryPass, runSingleSample } from "./gbench.ts";
import {
  type BaselineRun,
  type HostInfo,
  type LocalRun,
  median,
  type PreparedPair,
  type RevisionPair,
  readPrepared,
  summarizeLocal,
} from "./model.ts";
import { command, diagnostic } from "./process.ts";
import { renderBaselineReport, renderLocalReport } from "./report.ts";
import {
  type BinaryPair,
  buildCurrentBinaries,
  buildRevisionPair,
  fileSha256,
  harnessHash,
  resolveCommit,
  sha256,
  workingTreeDirty,
} from "./workspace.ts";

function hostInfo(cpu?: string): HostInfo {
  return {
    platform: platform(),
    release: release(),
    arch: arch(),
    cpu: cpus()[0]?.model ?? "unknown",
    affinity: cpu ?? "inherited",
    aslr: platform() === "linux" ? "disabled" : "uncontrolled",
  };
}

async function executePairedRun(options: {
  pair: RevisionPair;
  binaries: { baseline: BinaryPair; current: BinaryPair };
  out: string;
  cpu?: string;
}) {
  const { pair, binaries, out, cpu } = options;
  const run: LocalRun = {
    ...pair,
    kind: "revision-run",
    host: hostInfo(cpu),
    sampleCounts: Object.fromEntries(
      pair.cases.map((id) => [id, pair.samplesOverride ?? caseSampling(id).samples]),
    ),
    samples: {},
    memory: {},
  };
  const save = () => writeFile(join(out, "local.json"), `${JSON.stringify(run, null, 2)}\n`);
  await save();

  diagnostic(`Collecting epoch-scoped memory counters for ${run.cases.length} cases`);
  const [baseMem, currMem] = await Promise.all([
    runMemoryPass({ memBinary: binaries.baseline.memory, ids: run.cases }),
    runMemoryPass({ memBinary: binaries.current.memory, ids: run.cases }),
  ]);
  for (const id of run.cases) run.memory[id] = { baseline: baseMem[id], current: currMem[id] };
  await save();

  for (const [idx, id] of run.cases.entries()) {
    const budget = caseSampling(id);
    const count = run.sampleCounts[id];
    diagnostic(
      `[${idx + 1}/${run.cases.length}] Sampling ${id} (${count} AB/BA pairs${cpu ? `, CPU ${cpu}` : ""})`,
    );
    const pairs: { baseline: number; current: number }[] = [];
    for (let i = 0; i < count; i++) {
      const order: readonly ("baseline" | "current")[] =
        i % 2 === 0 ? ["baseline", "current"] : ["current", "baseline"];
      const pairSample = { baseline: 0, current: 0 };
      for (const role of order) {
        const res = await runSingleSample({
          binary: binaries[role].timing,
          id,
          warmupSeconds: budget.warmupSeconds,
          minTimeSeconds: budget.minTimeSeconds,
          cpu,
        });
        pairSample[role] = res.realTimeNs;
      }
      pairs.push(pairSample);
    }
    run.samples[id] = pairs;
    await save();
  }

  diagnostic("Measuring same-host std references (current binary once)");
  const refBatch = await runBenchmarkBatch({
    binary: binaries.current.timing,
    ids: Object.values(STD_VECTOR_REFS),
    repetitions: 5,
    warmupSeconds: 0.02,
    minTimeSeconds: 0.02,
    cpu,
  });
  run.stdVectorNs = {
    scanNs: median(refBatch.samples[STD_VECTOR_REFS.scan]),
    packNoteNs: median(refBatch.samples[STD_VECTOR_REFS.packNote]),
    copyOutNoteNs: median(refBatch.samples[STD_VECTOR_REFS.copyOutNote]),
    sortNs: median(refBatch.samples[STD_VECTOR_REFS.sort]),
    pushBackNs: median(refBatch.samples[STD_VECTOR_REFS.pushBack]),
    makeSharedNs: median(refBatch.samples[STD_VECTOR_REFS.makeShared]),
  };
  await save();

  summarizeLocal(run);
  return renderLocalReport(out, run);
}

/** Build baseline + current revisions, then either freeze `prepared.json` or measure immediately. */
export async function compareLocal(options: {
  root: string;
  baseline: string;
  cases: string[];
  out: string;
  samples?: number;
  cpu?: string;
  prepareOnly?: boolean;
}) {
  const { root, out } = options;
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
    options.cases,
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
    ...(options.samples ? { samplesOverride: options.samples } : {}),
  };

  if (options.prepareOnly) {
    const prepared: PreparedPair = { ...pair, kind: "prepared-revisions" };
    await writeFile(join(out, "prepared.json"), `${JSON.stringify(prepared, null, 2)}\n`);
    return { kind: "prepared-revisions", cases: cases.length, baseline, head };
  }
  return executePairedRun({ pair, binaries: built.binaries, out, cpu: options.cpu });
}

/** Verify frozen binaries and run all paired cases on a single measurement host. */
export async function comparePrepared(options: {
  root: string;
  prepared: string;
  out: string;
  cpu?: string;
}) {
  const { root, prepared, out } = options;
  const { kind: _kind, ...pair } = await readPrepared(prepared);
  if (platform() === "linux") await command("setarch", ["-R", "true"]);

  if (
    pair.source.harness !== (await harnessHash(root)) ||
    pair.source.catalog !== (await fileSha256(join(root, "bench/catalog.ts")))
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
      if (!relPath || isAbsolute(relPath) || relPath.split(/[\\/]/).includes(".."))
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
  return executePairedRun({ pair, binaries, out, cpu: options.cpu });
}

/** Build and run local container baseline comparisons (PyVec vs STL). */
export async function runBaselines(options: {
  root: string;
  workloads?: string[];
  repetitions: number;
  out: string;
  cpu?: string;
}) {
  const { root, repetitions, out, cpu } = options;
  if (platform() === "linux") await command("setarch", ["-R", "true"]);

  const head = await command("git", ["rev-parse", "HEAD"], { cwd: root, capture: true });
  const dirty = await workingTreeDirty(root);
  await mkdir(out, { recursive: false });

  const built = await buildCurrentBinaries(root, out);
  const workloads = options.workloads?.length ? options.workloads : WORKLOADS.map((w) => w.id);
  const cases = await assertCasesExist(
    [built.binaries.timing, built.binaries.memory],
    resolveBaselineCases(workloads),
  );

  diagnostic(`Collecting memory counters for ${cases.length} baseline cases`);
  const memory = await runMemoryPass({ memBinary: built.binaries.memory, ids: cases });

  diagnostic(`Timing ${cases.length} baseline cases (${repetitions} repetitions each)`);
  const timing = await runBenchmarkBatch({
    binary: built.binaries.timing,
    ids: cases,
    repetitions,
    warmupSeconds: 0.03,
    minTimeSeconds: 0.02,
    cpu,
  });

  const run: BaselineRun = {
    schema: 1,
    kind: "baselines",
    head,
    dirty,
    workloads,
    repetitions,
    build: built.provenance,
    host: hostInfo(cpu),
    gbenchContext: timing.context,
    cases,
    samplesNs: timing.samples,
    memory,
  };
  await writeFile(join(out, "baselines.json"), `${JSON.stringify(run, null, 2)}\n`);
  return renderBaselineReport(out, run);
}
