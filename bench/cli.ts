// SPDX-License-Identifier: MIT

import { access } from "node:fs/promises";
import { join, resolve } from "node:path";
import { pathToFileURL } from "node:url";
import { Command, InvalidArgumentError } from "commander";
import { z } from "zod";
import { renderBaselineReport } from "./baselines/report.ts";
import { runBaselines } from "./baselines/runner.ts";
import { renderLocalReport } from "./local/report.ts";
import { compareLocal, comparePrepared } from "./local/runner.ts";
import { type BaselinePlan, loadPlan, type PrPlan, resolvePlanCases } from "./plan.ts";
import { PR_SHARDS } from "./pr/paired.ts";
import { publishPrReport } from "./pr/publish.ts";
import { repositoryRoot, resultDirectory, runTask } from "./process.ts";

const cpuListSchema = z
  .string()
  .regex(/^\d+(?:-\d+)?(?:,\d+(?:-\d+)?)*$/)
  .refine((value) =>
    value.split(",").every((part) => {
      const [first, last = first] = part.split("-").map(Number);
      return Number.isSafeInteger(first) && Number.isSafeInteger(last) && first <= last;
    }),
  );

function parseCpuList(value: string) {
  if (!cpuListSchema.safeParse(value).success)
    throw new InvalidArgumentError("expected a Linux CPU list such as 0 or 0-3");
  return value;
}

function parseList(value: string) {
  const items = value.split(",").map((s) => s.trim());
  if (items.some((s) => !s)) throw new InvalidArgumentError("expected comma-separated values");
  return items;
}

function parsePositiveInt(min = 1) {
  return (value: string) => {
    const n = Number(value);
    if (!Number.isSafeInteger(n) || n < min)
      throw new InvalidArgumentError(`expected an integer >= ${min}`);
    return n;
  };
}

function parseShard(value: string) {
  const match = /^(\d+)\/(\d+)$/.exec(value);
  if (!match) throw new InvalidArgumentError("expected <index>/<count>, e.g. 1/2");
  const index = Number(match[1]);
  const count = Number(match[2]);
  if (index < 1 || count < 1 || index > count)
    throw new InvalidArgumentError("shard index must be between 1 and count");
  return { index, count };
}

const exists = (path: string) =>
  access(path).then(
    () => true,
    (error: NodeJS.ErrnoException) => (error.code === "ENOENT" ? false : Promise.reject(error)),
  );

/** Construct the pyvec benchmark CLI without side effects. */
export function createProgram() {
  const program = new Command()
    .name("bun run bench")
    .description("Paired revision benchmarks, STL container comparisons, SVG plots, and PR checks")
    .option("--verbose", "stream subprocess output instead of writing to a log file")
    .exitOverride();

  program
    .command("list [plan]")
    .description("Print resolved benchmark case IDs for a plan (default: pr)")
    .option("--groups <ids>", "comma-separated PR groups", parseList)
    .option("--filter <regex>", "regex filter over case IDs")
    .action(async (planName: string | undefined, opts: { groups?: string[]; filter?: string }) => {
      const plan = await loadPlan(planName ?? "pr", { groups: opts.groups, filter: opts.filter });
      console.log(JSON.stringify({ plan: plan.kind, cases: resolvePlanCases(plan) }, null, 2));
    });

  program
    .command("compare [revision]")
    .description("Compare working tree against a git revision (default: HEAD) for time and memory")
    .option("--plan <name-or-file>", "preset (smoke/local/pr) or TOML/JSON file", "local")
    .option("--groups <ids>", "comma-separated PR groups", parseList)
    .option("--filter <regex>", "regex filter over case IDs")
    .option("--samples <n>", "paired AB/BA samples per case (>= 10)", parsePositiveInt(10))
    .option("--cpu <list>", "pin timing to Linux CPU list", parseCpuList)
    .option("--out <directory>", "new output directory")
    .action(
      async (
        revision: string | undefined,
        opts: {
          plan: string;
          groups?: string[];
          filter?: string;
          samples?: number;
          cpu?: string;
          out?: string;
        },
      ) => {
        const plan = await loadPlan(opts.plan, {
          groups: opts.groups,
          filter: opts.filter,
          samples: opts.samples,
        });
        if (plan.kind !== "pr") throw new InvalidArgumentError("compare requires a PR plan");
        const root = await repositoryRoot();
        const out = resultDirectory(root, opts.out);
        await runTask(out, Boolean(program.opts().verbose), () =>
          compareLocal({
            root,
            baseline: revision ?? "HEAD",
            plan: plan as PrPlan,
            out,
            cpu: opts.cpu,
          }),
        );
      },
    );

  program
    .command("baselines")
    .description("Compare PyVec modes against std::vector, std::deque, and std::vector<shared_ptr>")
    .option("--plan <name-or-file>", "preset (baselines) or TOML/JSON file", "baselines")
    .option("--workloads <ids>", "comma-separated workload IDs", parseList)
    .option("--repetitions <n>", "Google Benchmark repetitions (>= 3)", parsePositiveInt(3))
    .option("--cpu <list>", "pin timing to Linux CPU list", parseCpuList)
    .option("--out <directory>", "new output directory")
    .action(
      async (opts: {
        plan: string;
        workloads?: string[];
        repetitions?: number;
        cpu?: string;
        out?: string;
      }) => {
        const plan = await loadPlan(opts.plan, {
          workloads: opts.workloads,
          repetitions: opts.repetitions,
        });
        if (plan.kind !== "baseline")
          throw new InvalidArgumentError("baselines requires a baseline plan");
        const root = await repositoryRoot();
        const out = resultDirectory(root, opts.out);
        await runTask(out, Boolean(program.opts().verbose), () =>
          runBaselines({ root, plan: plan as BaselinePlan, out, cpu: opts.cpu }),
        );
      },
    );

  program
    .command("report <directory>")
    .description(
      "Regenerate SVG figures and Markdown tables from persisted JSON without rebuilding",
    )
    .action(async (directory: string) => {
      const dir = resolve(directory);
      if (await exists(join(dir, "local.json"))) {
        const result = await renderLocalReport(dir);
        console.log(JSON.stringify({ out: dir, result }));
        return;
      }
      if (await exists(join(dir, "baselines.json"))) {
        const result = await renderBaselineReport(dir);
        console.log(JSON.stringify({ out: dir, result }));
        return;
      }
      throw new Error(`No local.json or baselines.json found in ${dir}`);
    });

  const pr = program
    .command("pr")
    .description("PR-level benchmark stages: matrix, prepare, measure, and publish");

  pr.command("matrix")
    .description("Print the GitHub Actions shard matrix JSON")
    .action(() => {
      console.log(
        JSON.stringify({
          include: Array.from({ length: PR_SHARDS }, (_, i) => ({
            shard: `${i + 1}/${PR_SHARDS}`,
            artifact: `paired-${i + 1}`,
          })),
        }),
      );
    });

  pr.command("prepare [revision]")
    .description("Build and freeze baseline/current timing + memory binaries without measuring")
    .option("--plan <name-or-file>", "PR plan preset or file", "pr")
    .option("--out <directory>", "new prepared output directory")
    .action(async (revision: string | undefined, opts: { plan: string; out?: string }) => {
      const plan = await loadPlan(opts.plan);
      if (plan.kind !== "pr") throw new InvalidArgumentError("pr prepare requires a PR plan");
      const root = await repositoryRoot();
      const out = resultDirectory(root, opts.out);
      await runTask(out, Boolean(program.opts().verbose), () =>
        compareLocal({
          root,
          baseline: revision ?? "HEAD",
          plan: plan as PrPlan,
          out,
          prepareOnly: true,
        }),
      );
    });

  pr.command("measure <prepared-dir>")
    .description("Verify frozen binaries and run paired timing + memory measurements on a shard")
    .option("--shard <index/count>", "measure one balanced shard", parseShard)
    .option("--cpu <list>", "pin timing to Linux CPU list", parseCpuList)
    .option("--out <directory>", "new shard output directory")
    .action(
      async (
        preparedDir: string,
        opts: { shard?: { index: number; count: number }; cpu?: string; out?: string },
      ) => {
        const root = await repositoryRoot();
        const out = resultDirectory(root, opts.out);
        await runTask(out, Boolean(program.opts().verbose), () =>
          comparePrepared({
            root,
            prepared: resolve(preparedDir),
            out,
            cpu: opts.cpu,
            shard: opts.shard,
          }),
        );
      },
    );

  pr.command("publish")
    .description("Validate PR shards, publish SVG charts, update Check Run and PR comment")
    .requiredOption("--prepared <dir>", "prepared revision directory")
    .requiredOption("--artifacts <dir>", "directory containing paired-* shard folders")
    .requiredOption("--hash <sha>", "measured PR head commit SHA")
    .requiredOption("--base-hash <sha>", "measured baseline commit SHA")
    .option("--base-ref <ref>", "PR base branch name", "main")
    .option("--pr <number>", "PR number for comment and image path")
    .option("--publish", "publish GitHub Check Run, PR comment, and SVG images", false)
    .action(
      async (opts: {
        prepared: string;
        artifacts: string;
        hash: string;
        baseHash: string;
        baseRef: string;
        pr?: string;
        publish: boolean;
      }) => {
        const result = await publishPrReport({
          prepared: resolve(opts.prepared),
          artifacts: resolve(opts.artifacts),
          hash: opts.hash,
          baseHash: opts.baseHash,
          baseRef: opts.baseRef,
          prNumber: opts.pr,
          publish: opts.publish,
          token: process.env.GITHUB_TOKEN,
        });
        console.log(JSON.stringify(result));
      },
    );

  return program;
}

if (process.argv[1] && import.meta.url === pathToFileURL(resolve(process.argv[1])).href) {
  createProgram()
    .parseAsync()
    .catch((error: unknown) => {
      if (
        error instanceof Error &&
        "code" in error &&
        ["commander.helpDisplayed", "commander.help"].includes(String(error.code))
      )
        return;
      if (
        !(error instanceof Error && "code" in error && String(error.code).startsWith("commander."))
      )
        console.error(
          JSON.stringify({ error: error instanceof Error ? error.message : String(error) }),
        );
      process.exitCode = 1;
    });
}
