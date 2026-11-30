// SPDX-License-Identifier: MIT

import { AsyncLocalStorage } from "node:async_hooks";
import { spawn } from "node:child_process";
import { writeSync } from "node:fs";
import { mkdir, open } from "node:fs/promises";
import { dirname, join, resolve } from "node:path";

const commandLog = new AsyncLocalStorage<number>();

/** Write progress alongside command diagnostics, never into structured stdout. */
export function diagnostic(message: string) {
  const fd = commandLog.getStore();
  if (fd === undefined) process.stderr.write(`${message}\n`);
  else writeSync(fd, `${message}\n`);
}

/** Keep subprocess output in one log for the lifetime of a complete operation. */
export async function withCommandLog<T>(path: string, operation: () => Promise<T>): Promise<T> {
  const log = await open(path, "wx");
  try {
    return await commandLog.run(log.fd, operation);
  } finally {
    await log.close();
  }
}

/** An operator cancellation, distinct from an unsuccessful child exit. */
export class CommandCancelledError extends Error {
  constructor(signal: NodeJS.Signals) {
    super(`Operation cancelled by ${signal}`);
    this.name = "CommandCancelledError";
  }
}

interface CommandOptions {
  cwd?: string;
  env?: NodeJS.ProcessEnv;
  capture?: boolean;
}

/** Run a command, forwarding diagnostics and rejecting unsuccessful exits. */
export function command(
  program: string,
  args: string[],
  options: CommandOptions = {},
): Promise<string> {
  return new Promise((resolvePromise, reject) => {
    const ownsGroup = process.platform !== "win32" && process.env.PYVEC_COMMAND_GROUP !== "1";
    const child = spawn(program, args, {
      detached: ownsGroup,
      cwd: options.cwd,
      env: { ...process.env, ...options.env, PYVEC_COMMAND_GROUP: "1" },
      stdio: [
        "ignore",
        options.capture ? "pipe" : (commandLog.getStore() ?? "inherit"),
        commandLog.getStore() ?? "inherit",
      ],
    });
    let output = "";
    if (options.capture) {
      child.stdout?.setEncoding("utf8").on("data", (chunk: string) => {
        output += chunk;
      });
    }
    const terminate = (signal: NodeJS.Signals) => {
      if (!ownsGroup) child.kill(signal);
      else if (child.pid) {
        try {
          process.kill(-child.pid, signal);
        } catch (error) {
          if ((error as NodeJS.ErrnoException).code !== "ESRCH") throw error;
        }
      }
    };
    let cancelled: CommandCancelledError | undefined;
    let escalation: ReturnType<typeof setTimeout> | undefined;
    const interrupt = (signal: NodeJS.Signals) => {
      if (cancelled) {
        terminate("SIGKILL");
        return;
      }
      cancelled = new CommandCancelledError(signal);
      terminate("SIGTERM");
      escalation = setTimeout(() => terminate("SIGKILL"), 1000);
      escalation.unref();
    };
    process.on("SIGINT", interrupt);
    process.on("SIGTERM", interrupt);
    child.once("error", reject);
    child.once("close", (code, signal) => {
      if (cancelled) terminate("SIGKILL");
      if (escalation) clearTimeout(escalation);
      process.removeListener("SIGINT", interrupt);
      process.removeListener("SIGTERM", interrupt);
      if (cancelled) reject(cancelled);
      else if (code === 0) resolvePromise(output.trim());
      else {
        if (output) diagnostic(output.trimEnd());
        reject(new Error(`${program} ${args.join(" ")} exited with ${signal ?? code}`));
      }
    });
  });
}

/** Resolve the git repository root. */
export function repositoryRoot() {
  return command("git", ["rev-parse", "--show-toplevel"], { capture: true });
}

/** Resolve a new result directory without creating it. */
export function resultDirectory(root: string, out?: string) {
  return resolve(out ?? join(root, "bench/results", new Date().toISOString().replaceAll(":", "-")));
}

/** Emit one compact JSON summary while retaining full diagnostics in a log file. */
export async function runTask<T>(
  out: string,
  verbose: boolean,
  operation: () => Promise<T>,
  log = `${out}.log`,
) {
  await mkdir(dirname(out), { recursive: true });
  try {
    const result = verbose ? await operation() : await withCommandLog(log, operation);
    console.log(
      JSON.stringify({ out, ...(verbose ? {} : { log }), result: result ?? "completed" }),
    );
    return result;
  } catch (error) {
    const message = error instanceof Error ? error.message : String(error);
    throw new Error(verbose ? message : `${message}; log: ${log}`, { cause: error });
  }
}
