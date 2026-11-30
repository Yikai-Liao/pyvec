// SPDX-License-Identifier: MIT

import { platform } from "node:os";
import { basename, dirname } from "node:path";
import { z } from "zod";
import { command } from "./process.ts";

const benchmarkEntrySchema = z.object({
  name: z.string(),
  run_name: z.string(),
  run_type: z.enum(["iteration", "aggregate"]),
  repetitions: z.number().int().positive().optional(),
  repetition_index: z.number().int().nonnegative().optional(),
  iterations: z.number().int().nonnegative(),
  real_time: z.number().positive(),
  cpu_time: z.number().nonnegative(),
  time_unit: z.string(),
  aggregate_name: z.string().optional(),
  items_per_second: z.number().optional(),
  peak_bytes: z.number().nonnegative().optional(),
  retained_bytes: z.number().nonnegative().optional(),
  retained_allocs: z.number().nonnegative().optional(),
  alloc_bytes: z.number().nonnegative().optional(),
  alloc_count: z.number().nonnegative().optional(),
  bytes_per_elem: z.number().nonnegative().optional(),
});

const gbenchOutputSchema = z.object({
  context: z.object({
    date: z.string(),
    host_name: z.string(),
    num_cpus: z.number().int().positive(),
    mhz_per_cpu: z.number().optional(),
    cpu_scaling_enabled: z.boolean().optional(),
    library_version: z.string(),
    library_build_type: z.string(),
  }),
  benchmarks: z.array(benchmarkEntrySchema),
});

export type GBenchOutput = z.infer<typeof gbenchOutputSchema>;
export type GBenchEntry = z.infer<typeof benchmarkEntrySchema>;

export interface MemoryObservation {
  peakBytes: number;
  retainedBytes: number;
  retainedAllocs: number;
  allocBytes: number;
  allocCount: number;
  bytesPerElem: number;
}

/** Escape a benchmark case ID for Google Benchmark's exact regex filter. */
export function exactFilter(id: string) {
  return `^${id.replace(/[.*+?^${}()|[\]\\]/g, "\\$&")}$`;
}

/** Parse Google Benchmark's official `--benchmark_format=json` stdout. */
export function parseGBenchJson(stdout: string): GBenchOutput {
  const start = stdout.indexOf("{");
  if (start < 0) throw new Error("Google Benchmark produced no JSON output");
  return gbenchOutputSchema.parse(JSON.parse(stdout.slice(start)));
}

/** Single execution boundary for invoking a Google Benchmark binary and decoding its JSON. */
async function execGBench(options: {
  binary: string;
  filter: string;
  repetitions: number;
  minTime: string;
  warmupSeconds?: number;
  cpu?: string;
  disableAslr?: boolean;
}): Promise<GBenchOutput> {
  const argv = [
    ...(options.cpu && platform() === "linux" ? ["taskset", "-c", options.cpu] : []),
    `./${basename(options.binary)}`,
    `--benchmark_filter=${options.filter}`,
    "--benchmark_format=json",
    "--benchmark_time_unit=ns",
    `--benchmark_repetitions=${options.repetitions}`,
    `--benchmark_min_time=${options.minTime}`,
    ...(options.warmupSeconds !== undefined
      ? [`--benchmark_min_warmup_time=${options.warmupSeconds}`]
      : []),
  ];
  if (options.disableAslr && platform() === "linux") argv.unshift("setarch", "-R");
  const raw = await command(argv[0], argv.slice(1), {
    cwd: dirname(options.binary),
    capture: true,
  });
  return parseGBenchJson(raw);
}

/** List all registered benchmark case IDs from a compiled executable. */
export async function listBenchmarkCases(binary: string): Promise<string[]> {
  const output = await command(binary, ["--benchmark_list_tests=true"], { capture: true });
  return output
    .split(/\r?\n/)
    .map((line) => line.trim())
    .filter(Boolean);
}

/** Verify every expected case ID is registered in all provided executables. */
export async function assertCasesExist(binaries: string[], expected: string[]): Promise<string[]> {
  const listings = await Promise.all(binaries.map((binary) => listBenchmarkCases(binary)));
  for (const list of listings) {
    const set = new Set(list);
    for (const id of expected) {
      if (!set.has(id)) throw new Error(`Case ${id} is missing from compiled benchmark binary`);
    }
  }
  return expected;
}

/** Execute one fresh-process Google Benchmark timing sample with ASLR disabled on Linux. */
export async function runSingleSample(options: {
  binary: string;
  id: string;
  warmupSeconds: number;
  minTimeSeconds: number;
  cpu?: string;
}): Promise<{ realTimeNs: number; cpuTimeNs: number; iterations: number }> {
  const parsed = await execGBench({
    binary: options.binary,
    filter: exactFilter(options.id),
    repetitions: 1,
    minTime: `${options.minTimeSeconds}s`,
    warmupSeconds: options.warmupSeconds,
    cpu: options.cpu,
    disableAslr: true,
  });
  const iter = parsed.benchmarks.find(
    (entry) => entry.run_type === "iteration" && entry.run_name === options.id,
  );
  if (iter?.time_unit !== "ns")
    throw new Error(`Missing nanosecond iteration sample for ${options.id}`);
  return {
    realTimeNs: iter.real_time,
    cpuTimeNs: iter.cpu_time,
    iterations: iter.iterations,
  };
}

/** Execute multiple repetitions of selected cases via Google Benchmark JSON output. */
export async function runBenchmarkBatch(options: {
  binary: string;
  ids: string[];
  repetitions: number;
  warmupSeconds: number;
  minTimeSeconds: number;
  cpu?: string;
}): Promise<{ context: GBenchOutput["context"]; samples: Record<string, number[]> }> {
  const parsed = await execGBench({
    binary: options.binary,
    filter: options.ids.map(exactFilter).join("|"),
    repetitions: options.repetitions,
    minTime: `${options.minTimeSeconds}s`,
    warmupSeconds: options.warmupSeconds,
    cpu: options.cpu,
    disableAslr: true,
  });
  const samples: Record<string, number[]> = Object.fromEntries(options.ids.map((id) => [id, []]));
  for (const entry of parsed.benchmarks) {
    if (entry.run_type !== "iteration") continue;
    if (entry.time_unit !== "ns") throw new Error(`Expected ns unit for ${entry.run_name}`);
    if (entry.run_name in samples) samples[entry.run_name].push(entry.real_time);
  }
  for (const id of options.ids) {
    if (samples[id].length !== options.repetitions) {
      throw new Error(
        `Expected ${options.repetitions} repetitions for ${id}, got ${samples[id].length}`,
      );
    }
  }
  return { context: parsed.context, samples };
}

/** Collect deterministic single-iteration heap memory counters from `pyvec_bench_mem`. */
export async function runMemoryPass(options: {
  memBinary: string;
  ids: string[];
}): Promise<Record<string, MemoryObservation>> {
  const parsed = await execGBench({
    binary: options.memBinary,
    filter: options.ids.map(exactFilter).join("|"),
    repetitions: 1,
    minTime: "1x",
  });
  const results: Record<string, MemoryObservation> = {};
  for (const entry of parsed.benchmarks) {
    if (entry.run_type !== "iteration") continue;
    if (
      entry.peak_bytes === undefined ||
      entry.retained_bytes === undefined ||
      entry.retained_allocs === undefined ||
      entry.alloc_bytes === undefined ||
      entry.alloc_count === undefined ||
      entry.bytes_per_elem === undefined
    ) {
      throw new Error(`Missing memory counters for ${entry.run_name}; expected pyvec_bench_mem`);
    }
    results[entry.run_name] = {
      peakBytes: Math.round(entry.peak_bytes),
      retainedBytes: Math.round(entry.retained_bytes),
      retainedAllocs: Math.round(entry.retained_allocs),
      allocBytes: Math.round(entry.alloc_bytes),
      allocCount: Math.round(entry.alloc_count),
      bytesPerElem: entry.bytes_per_elem,
    };
  }
  for (const id of options.ids) {
    if (!(id in results)) throw new Error(`Missing memory measurement for ${id}`);
  }
  return results;
}
