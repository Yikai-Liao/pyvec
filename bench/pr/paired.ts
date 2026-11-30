// SPDX-License-Identifier: MIT

import { readdir, readFile } from "node:fs/promises";
import { join } from "node:path";
import {
  type ComparisonSummary,
  type LocalRun,
  readPrepared,
  shardCases,
  summarizeComparison,
  summarizeLocal,
} from "../local/model.ts";
import { parsePlan } from "../plan.ts";

/** Hosted PR shard count: 16 cases across 2 shards keeps wall time under ~2 minutes. */
export const PR_SHARDS = 2;

export interface PairedSource {
  hash: string;
  baseHash: string;
}

/** Validate complete, disjoint PR shards against `prepared.json` and merge into one summary. */
export async function readPairedShards(
  directory: string,
  source: PairedSource,
  preparedDir: string,
): Promise<{ runs: LocalRun[]; summary: ComparisonSummary }> {
  const reference = await readPrepared(preparedDir);
  const expectedCases = reference.cases;
  const expectedPlan = JSON.stringify(reference.plan);
  if (reference.head !== source.hash || reference.baseline !== source.baseHash || reference.dirty)
    throw new Error("Expected this run's clean unmeasured prepared pair");

  const runs: LocalRun[] = [];
  for (const name of await readdir(directory)) {
    if (!name.startsWith("paired-")) continue;
    const plan = parsePlan(JSON.parse(await readFile(join(directory, name, "plan.json"), "utf8")));
    if (JSON.stringify(plan) !== expectedPlan) throw new Error("Unexpected PR benchmark plan");
    const run = JSON.parse(await readFile(join(directory, name, "local.json"), "utf8")) as LocalRun;
    runs.push(run);
  }
  if (!runs.length) throw new Error("No completed measurement shards");

  const count = runs[0].shard?.count;
  if (count !== runs.length) throw new Error("Missing measurement shards");

  const seenIndexes = new Set<number>();
  for (const run of runs) {
    const shard = run.shard;
    if (
      run.schema !== 1 ||
      run.protocol !== "paired-gbench-v1" ||
      run.host.aslr !== "disabled" ||
      run.dirty ||
      run.head !== source.hash ||
      run.baseline !== source.baseHash ||
      !shard ||
      shard.count !== count ||
      seenIndexes.has(shard.index) ||
      JSON.stringify(shard.allCases) !== JSON.stringify(expectedCases) ||
      JSON.stringify(run.source) !== JSON.stringify(reference.source) ||
      JSON.stringify(run.binaries) !== JSON.stringify(reference.binaries) ||
      JSON.stringify(run.builds) !== JSON.stringify(reference.builds) ||
      JSON.stringify(run.cases) !== JSON.stringify(shardCases(shard.allCases, shard.index, count))
    )
      throw new Error("Incompatible, duplicate, or misattributed measurement shards");
    seenIndexes.add(shard.index);
  }

  const orderedRuns = runs.toSorted((a, b) => a.shard!.index - b.shard!.index);
  const summaries = orderedRuns.flatMap((run) => summarizeLocal(run));
  return { runs: orderedRuns, summary: summarizeComparison(summaries) };
}
