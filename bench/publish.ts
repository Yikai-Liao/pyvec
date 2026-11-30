// SPDX-License-Identifier: MIT

import { appendFile, readFile } from "node:fs/promises";
import { join } from "node:path";
import { context as defaultContext, getOctokit } from "@actions/github";
import {
  type ComparisonSummary,
  formatBytes,
  hasMemoryImprovement,
  hasMemoryRegression,
  isAnchorCase,
  type LocalRun,
  readPrepared,
  summarizeComparison,
  summarizeLocal,
} from "./model.ts";
import { formatChange } from "./plot/annotations.ts";
import {
  renderAnchorLine,
  renderComparisonTable,
  renderMemoryChangesSvg,
  renderTimeChangesSvg,
} from "./report.ts";

export type GitHub = ReturnType<typeof getOctokit>;
export type ActionContext = Pick<typeof defaultContext, "repo" | "serverUrl" | "runId">;

const CHECK_NAME = "Benchmarks";
const COMMENT_MARKER = "pyvec-bench-report";
const IMAGE_BRANCH = "benchmark-images";
const shortSha = (sha: string) => sha.slice(0, 7);

/** Validate the single-runner measurement against `prepared.json` and summarize it. */
export async function readValidatedMeasurement(options: {
  prepared: string;
  measurement: string;
  hash: string;
  baseHash: string;
}): Promise<ComparisonSummary> {
  const ref = await readPrepared(options.prepared);
  if (ref.head !== options.hash || ref.baseline !== options.baseHash || ref.dirty)
    throw new Error("Expected this run's clean unmeasured prepared pair");
  const run = JSON.parse(
    await readFile(join(options.measurement, "local.json"), "utf8"),
  ) as LocalRun;
  if (
    run.schema !== 1 ||
    run.kind !== "revision-run" ||
    run.protocol !== "paired-gbench-v1" ||
    run.host.aslr !== "disabled" ||
    run.dirty ||
    run.head !== options.hash ||
    run.baseline !== options.baseHash ||
    JSON.stringify(run.cases) !== JSON.stringify(ref.cases) ||
    JSON.stringify(run.source) !== JSON.stringify(ref.source) ||
    JSON.stringify(run.binaries) !== JSON.stringify(ref.binaries) ||
    JSON.stringify(run.builds) !== JSON.stringify(ref.builds)
  )
    throw new Error("Measurement artifact does not match this run's prepared revision pair");
  return summarizeComparison(summarizeLocal(run));
}

async function publishImages(options: {
  github: GitHub;
  ctx: ActionContext;
  hash: string;
  prNumber?: string;
  images: { name: string; svg: string }[];
}): Promise<Record<string, string>> {
  const { github, ctx, hash, prNumber, images } = options;
  const repo = ctx.repo;
  const ref = `refs/heads/${IMAGE_BRANCH}`;
  const directory = prNumber ? `pr-${prNumber}` : `run-${shortSha(hash)}`;

  for (let attempt = 0; ; attempt++) {
    const { data: matches } = await github.rest.git.listMatchingRefs({
      ...repo,
      ref: `heads/${IMAGE_BRANCH}`,
    });
    const head = matches.find((m) => m.ref === ref)?.object.sha;
    const baseTree = head
      ? (await github.rest.git.getCommit({ ...repo, commit_sha: head })).data.tree.sha
      : undefined;
    const { data: tree } = await github.rest.git.createTree({
      ...repo,
      base_tree: baseTree,
      tree: images.map(({ name, svg }) => ({
        path: `${directory}/${name}`,
        mode: "100644",
        type: "blob",
        content: svg,
      })),
    });
    const { data: commit } = await github.rest.git.createCommit({
      ...repo,
      tree: tree.sha,
      parents: head ? [head] : [],
      author: {
        name: "github-actions[bot]",
        email: "41898282+github-actions[bot]@users.noreply.github.com",
      },
      message: `Publish benchmark charts for ${prNumber ? `PR #${prNumber}` : shortSha(hash)} (${shortSha(hash)})`,
    });
    try {
      if (head) {
        await github.rest.git.updateRef({
          ...repo,
          ref: `heads/${IMAGE_BRANCH}`,
          sha: commit.sha,
          force: false,
        });
      } else {
        await github.rest.git.createRef({ ...repo, ref, sha: commit.sha });
      }
    } catch (error) {
      if (
        attempt < 2 &&
        error instanceof Error &&
        "status" in error &&
        (error.status === 409 || error.status === 422)
      )
        continue;
      throw error;
    }
    return Object.fromEntries(
      images.map(({ name }) => [
        name,
        `https://raw.githubusercontent.com/${repo.owner}/${repo.repo}/${commit.sha}/${directory}/${name}`,
      ]),
    );
  }
}

/** Render the PR Markdown shared by Check Run, PR comment, and Job Summary. */
export function renderPrMarkdown(options: {
  summary: ComparisonSummary;
  hash: string;
  baseHash: string;
  baseRef: string;
  runUrl: string;
  timeChartUrl?: string;
  memoryChartUrl?: string;
  imagesUnavailable?: boolean;
}): string {
  const { summary, hash, baseHash, baseRef, runUrl } = options;
  const changed = summary.rows.filter(
    (row) =>
      !isAnchorCase(row.id) &&
      (row.verdict !== "within noise" || hasMemoryRegression(row) || hasMemoryImprovement(row)),
  );
  const out = [`### Benchmarks · ${summary.headline}`];
  const anchorLine = renderAnchorLine(summary);
  if (anchorLine) out.push("", anchorLine);

  if (summary.slower.length || summary.memHigher.length) {
    out.push("", "> [!CAUTION]");
    if (summary.slower.length) {
      out.push(`> **${summary.slower.length} cases slower** (99% interval > +5%):`);
      for (const row of summary.slower.slice(0, 3))
        out.push(`> - \`${row.id}\`: **${formatChange(row.ratio - 1)}**`);
    }
    if (summary.memHigher.length) {
      out.push(`> **${summary.memHigher.length} cases increased heap memory / allocations**:`);
      for (const row of summary.memHigher.slice(0, 3)) {
        out.push(
          `> - \`${row.id}\`: peak **${formatBytes(row.memory.currentPeakBytes)}**, retained **${formatBytes(row.memory.currentRetainedBytes)}**, allocs **${row.memory.currentAllocCount}**`,
        );
      }
    }
  }

  if (summary.faster.length || summary.memLower.length) {
    const highlights = [
      ...(summary.faster.length
        ? [
            `**${summary.faster.length} cases faster** (best: \`${summary.faster[0].id}\` **${formatChange(summary.faster[0].ratio - 1)}**)`,
          ]
        : []),
      ...(summary.memLower.length
        ? [`**${summary.memLower.length} cases reduced heap memory**`]
        : []),
    ];
    out.push("", "> [!TIP]", `> ${highlights.join(" · ")}.`);
  }

  if (options.timeChartUrl)
    out.push("", `![Time changes against ${baseRef}](${options.timeChartUrl})`);
  if (options.memoryChartUrl)
    out.push("", `![Heap memory changes against ${baseRef}](${options.memoryChartUrl})`);

  if (changed.length) {
    out.push(
      "",
      `<details open><summary>${changed.length} changed cases</summary>`,
      "",
      renderComparisonTable(changed),
      "",
      "</details>",
    );
  }
  out.push(
    "",
    `<details><summary>All ${summary.rows.length} cases</summary>`,
    "",
    renderComparisonTable(summary.rows),
    "",
    "</details>",
    "",
    `<sub>${[
      `\`${shortSha(hash)}\` vs \`${baseRef}\` (\`${shortSha(baseHash)}\`)`,
      `Time geomean ${formatChange(summary.timeGeomean - 1)}`,
      `Peak heap ${formatChange(summary.peakGeomean - 1)}`,
      `Retained heap ${formatChange(summary.retainedGeomean - 1)}`,
      `[Run](${runUrl})`,
      ...(options.imagesUnavailable ? ["Images unavailable"] : []),
    ].join(" · ")}</sub>`,
  );
  return out.join("\n");
}

async function upsertPrComment(options: {
  github: GitHub;
  ctx: ActionContext;
  prNumber: number;
  hash: string;
  body: string;
  log: (msg: string) => void;
}) {
  const { github, ctx, prNumber, hash, body, log } = options;
  const repo = ctx.repo;
  const { data: pr } = await github.rest.pulls.get({ ...repo, pull_number: prNumber });
  if (pr.state !== "open" || pr.head.sha !== hash) {
    log(`PR #${prNumber} moved past ${shortSha(hash)}; report stays in the job summary.`);
    return;
  }
  const comments = (
    await github.paginate(github.rest.issues.listComments, {
      ...repo,
      issue_number: prNumber,
      per_page: 100,
    })
  ).filter(
    (c) =>
      c.user?.login === "github-actions[bot]" && c.body?.includes(`<!-- ${COMMENT_MARKER} sha=`),
  );
  const tag = `<!-- ${COMMENT_MARKER} sha=${hash} -->`;
  const full = `${tag}\n${body}`;
  const same = comments.find((c) => c.body?.startsWith(tag));
  if (same) {
    await github.rest.issues.updateComment({ ...repo, comment_id: same.id, body: full });
  } else {
    await github.rest.issues.createComment({ ...repo, issue_number: prNumber, body: full });
  }
  for (const old of comments) {
    if (old === same) continue;
    await github.graphql(
      "mutation($id: ID!) { minimizeComment(input: {subjectId: $id, classifier: OUTDATED}) { clientMutationId } }",
      { id: old.node_id },
    );
  }
}

/** Validate the PR run, publish SVGs/Check Run/PR comment (same-repo PRs), and write Job Summary. */
export async function publishPrReport(options: {
  prepared: string;
  measurement: string;
  hash: string;
  baseHash: string;
  baseRef?: string;
  prNumber?: string;
  publish?: boolean;
  token?: string;
  summaryFile?: string;
  github?: GitHub;
  ctx?: ActionContext;
  log?: (msg: string) => void;
}) {
  const baseRef = options.baseRef ?? "main";
  const publish = Boolean(options.publish);
  const ctx = options.ctx ?? defaultContext;
  const github = options.github ?? getOctokit(options.token || "read-only");
  const log = options.log ?? ((msg: string) => console.error(msg));
  const runUrl = `${ctx.serverUrl}/${ctx.repo.owner}/${ctx.repo.repo}/actions/runs/${ctx.runId}`;

  const checkId = publish
    ? (
        await github.rest.checks.create({
          ...ctx.repo,
          name: CHECK_NAME,
          head_sha: options.hash,
          external_id: String(ctx.runId),
          status: "in_progress",
          details_url: runUrl,
        })
      ).data.id
    : undefined;

  let summary: ComparisonSummary | undefined;
  let failureReason = "";
  try {
    summary = await readValidatedMeasurement(options);
  } catch (error) {
    failureReason = error instanceof Error ? error.message : String(error);
  }

  let imageLinks: Record<string, string> = {};
  let imagesUnavailable = false;
  if (summary && publish) {
    try {
      imageLinks = await publishImages({
        github,
        ctx,
        hash: options.hash,
        prNumber: options.prNumber,
        images: [
          { name: "changes.svg", svg: renderTimeChangesSvg(summary, baseRef) },
          { name: "memory.svg", svg: renderMemoryChangesSvg(summary, baseRef) },
        ],
      });
    } catch (error) {
      log(`Benchmark image publication failed: ${String(error)}`);
      imagesUnavailable = true;
    }
  }

  const body = summary
    ? renderPrMarkdown({
        summary,
        hash: options.hash,
        baseHash: options.baseHash,
        baseRef,
        runUrl,
        timeChartUrl: imageLinks["changes.svg"],
        memoryChartUrl: imageLinks["memory.svg"],
        imagesUnavailable,
      })
    : `### Benchmarks · results unavailable\n\n**${shortSha(options.hash)}** results could not be validated: ${failureReason}. See the [workflow run](${runUrl}).`;

  if (checkId !== undefined) {
    await github.rest.checks.update({
      ...ctx.repo,
      check_run_id: checkId,
      status: "completed",
      conclusion: !summary || summary.regressions > 0 ? "failure" : "success",
      details_url: runUrl,
      output: {
        title: summary ? summary.headline : "Results could not be validated",
        summary: body.slice(0, 65000),
      },
    });
  }

  const summaryPath = options.summaryFile ?? process.env.GITHUB_STEP_SUMMARY;
  if (summaryPath) await appendFile(summaryPath, `${body}\n`);

  if (publish && options.prNumber) {
    await upsertPrComment({
      github,
      ctx,
      prNumber: Number(options.prNumber),
      hash: options.hash,
      body,
      log,
    });
  }

  if (!summary) throw new Error(`Benchmark validation failed: ${failureReason}`);
  return {
    headline: summary.headline,
    cases: summary.rows.length,
    regressions: summary.regressions,
    timeGeomean: Number(summary.timeGeomean.toFixed(4)),
    peakGeomean: Number(summary.peakGeomean.toFixed(4)),
    retainedGeomean: Number(summary.retainedGeomean.toFixed(4)),
  };
}
