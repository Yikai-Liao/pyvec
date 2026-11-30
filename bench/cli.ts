// SPDX-License-Identifier: MIT

import { access } from "node:fs/promises";
import { join, resolve } from "node:path";
import { pathToFileURL } from "node:url";
import { Command, InvalidArgumentError } from "commander";
import { PR_PRESETS, resolveBaselineCases, resolvePrCases } from "./catalog.ts";
import { repositoryRoot, resultDirectory, runTask } from "./process.ts";
import { publishPrReport } from "./publish.ts";
import { renderBaselineReport, renderLocalReport } from "./report.ts";
import { compareLocal, comparePrepared, runBaselines } from "./runner.ts";

/** Parse a Linux `taskset -c` CPU list such as `0`, `0-3`, or `0,2-3`. */
export function parseCpuList(value: string): string {
  if (!/^\d+(?:-\d+)?(?:,\d+(?:-\d+)?)*$/.test(value))
    throw new InvalidArgumentError("expected a Linux CPU list such as 0 or 0-3");
  for (const part of value.split(",")) {
    const bounds = part.split("-").map(Number);
    const first = bounds[0];
    const last = bounds.length === 2 ? bounds[1] : first;
    if (!Number.isSafeInteger(first) || !Number.isSafeInteger(last) || first > last)
      throw new InvalidArgumentError(`invalid CPU range: ${part}`);
  }
  return value;
}

function parseList(value: string) {
  const items = value.split(",").map((s) => s.trim());
  if (items.some((s) => !s)) throw new InvalidArgumentError("expected comma-separated values");
  return items;
}

function parseIntMin(min: number) {
  return (value: string) => {
    const n = Number(value);
    if (!Number.isSafeInteger(n) || n < min)
      throw new InvalidArgumentError(`expected an integer >= ${min}`);
    return n;
  };
}

function parsePreset(value: string): keyof typeof PR_PRESETS {
  if (value in PR_PRESETS) return value as keyof typeof PR_PRESETS;
  throw new InvalidArgumentError(`expected one of: ${Object.keys(PR_PRESETS).join(", ")}`);
}

const exists = (path: string) =>
  access(path).then(
    () => true,
    (error: NodeJS.ErrnoException) => (error.code === "ENOENT" ? false : Promise.reject(error)),
  );

export function createProgram() {
  const program = new Command()
    .name("bun run bench")
    .description("Paired revision benchmarks, STL container comparisons, SVG plots, and PR checks")
    .option("--verbose", "stream subprocess output instead of writing to a log file")
    .exitOverride();

  program
    .command("list [preset]")
    .description("Print resolved benchmark case IDs (smoke|local|pr|baselines)")
    .option("--groups <ids>", "comma-separated PR groups", parseList)
    .option("--filter <regex>", "regex filter over PR case IDs")
    .action((preset: string | undefined, opts: { groups?: string[]; filter?: string }) => {
      if (preset === "baselines") {
        console.log(
          JSON.stringify({ preset: "baselines", cases: resolveBaselineCases() }, null, 2),
        );
        return;
      }
      const p = parsePreset(preset ?? "pr");
      console.log(
        JSON.stringify(
          {
            preset: p,
            cases: resolvePrCases({ preset: p, groups: opts.groups, filter: opts.filter }),
          },
          null,
          2,
        ),
      );
    });

  program
    .command("compare [revision]")
    .description("Compare working tree against a git revision (default: HEAD) for time and memory")
    .option("--plan <preset>", "preset (smoke|local|pr)", parsePreset, "local")
    .option("--groups <ids>", "comma-separated PR groups", parseList)
    .option("--filter <regex>", "regex filter over case IDs")
    .option("--samples <n>", "paired AB/BA samples per case (>= 10)", parseIntMin(10))
    .option("--cpu <list>", "pin timing to Linux CPU list", parseCpuList)
    .option("--out <directory>", "new output directory")
    .action(
      async (
        revision: string | undefined,
        opts: {
          plan: keyof typeof PR_PRESETS;
          groups?: string[];
          filter?: string;
          samples?: number;
          cpu?: string;
          out?: string;
        },
      ) => {
        const root = await repositoryRoot();
        const out = resultDirectory(root, opts.out);
        const cases = resolvePrCases({
          preset: opts.plan,
          groups: opts.groups,
          filter: opts.filter,
        });
        await runTask(out, Boolean(program.opts().verbose), () =>
          compareLocal({
            root,
            baseline: revision ?? "HEAD",
            cases,
            samples: opts.samples,
            cpu: opts.cpu,
            out,
          }),
        );
      },
    );

  program
    .command("baselines")
    .description("Compare PyVec modes against std::vector, std::deque, and std::vector<shared_ptr>")
    .option("--workloads <ids>", "comma-separated workload IDs", parseList)
    .option("--repetitions <n>", "Google Benchmark repetitions (>= 3)", parseIntMin(3), 9)
    .option("--cpu <list>", "pin timing to Linux CPU list", parseCpuList)
    .option("--out <directory>", "new output directory")
    .action(
      async (opts: { workloads?: string[]; repetitions: number; cpu?: string; out?: string }) => {
        const root = await repositoryRoot();
        const out = resultDirectory(root, opts.out);
        await runTask(out, Boolean(program.opts().verbose), () =>
          runBaselines({
            root,
            workloads: opts.workloads,
            repetitions: opts.repetitions,
            cpu: opts.cpu,
            out,
          }),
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
        console.log(JSON.stringify({ out: dir, result: await renderLocalReport(dir) }));
        return;
      }
      if (await exists(join(dir, "baselines.json"))) {
        console.log(JSON.stringify({ out: dir, result: await renderBaselineReport(dir) }));
        return;
      }
      throw new Error(`No local.json or baselines.json found in ${dir}`);
    });

  const pr = program
    .command("pr")
    .description("PR benchmark stages: prepare, measure, and publish");

  pr.command("prepare [revision]")
    .description("Build and freeze baseline/current timing + memory binaries without measuring")
    .option("--plan <preset>", "PR preset (smoke|local|pr)", parsePreset, "pr")
    .option("--out <directory>", "new prepared output directory")
    .action(
      async (
        revision: string | undefined,
        opts: { plan: keyof typeof PR_PRESETS; out?: string },
      ) => {
        const root = await repositoryRoot();
        const out = resultDirectory(root, opts.out);
        await runTask(out, Boolean(program.opts().verbose), () =>
          compareLocal({
            root,
            baseline: revision ?? "HEAD",
            cases: resolvePrCases({ preset: opts.plan }),
            out,
            prepareOnly: true,
          }),
        );
      },
    );

  pr.command("measure <prepared-dir>")
    .description("Verify frozen binaries and run all paired timing + memory cases on one host")
    .option("--cpu <list>", "pin timing to Linux CPU list", parseCpuList)
    .option("--out <directory>", "new output directory")
    .action(async (preparedDir: string, opts: { cpu?: string; out?: string }) => {
      const root = await repositoryRoot();
      const out = resultDirectory(root, opts.out);
      await runTask(out, Boolean(program.opts().verbose), () =>
        comparePrepared({ root, prepared: resolve(preparedDir), out, cpu: opts.cpu }),
      );
    });

  pr.command("publish")
    .description("Validate PR measurement, publish SVG charts, update Check Run and PR comment")
    .requiredOption("--prepared <dir>", "prepared revision directory")
    .requiredOption("--measurement <dir>", "measurement artifact directory containing local.json")
    .requiredOption("--hash <sha>", "measured PR head commit SHA")
    .requiredOption("--base-hash <sha>", "measured baseline commit SHA")
    .option("--base-ref <ref>", "PR base branch name", "main")
    .option("--pr <number>", "PR number for comment and image path")
    .option("--publish", "publish GitHub Check Run, PR comment, and SVG images", false)
    .action(
      async (opts: {
        prepared: string;
        measurement: string;
        hash: string;
        baseHash: string;
        baseRef: string;
        pr?: string;
        publish: boolean;
      }) => {
        const result = await publishPrReport({
          prepared: resolve(opts.prepared),
          measurement: resolve(opts.measurement),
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
