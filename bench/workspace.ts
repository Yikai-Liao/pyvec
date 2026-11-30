// SPDX-License-Identifier: MIT

import { createHash } from "node:crypto";
import { access, cp, mkdir, mkdtemp, readFile, rm, writeFile } from "node:fs/promises";
import { tmpdir } from "node:os";
import { dirname, join } from "node:path";
import { command, diagnostic } from "./process.ts";

export interface BuildProvenance {
  cxx: string;
  cxx_version: string;
  cmake_version: string;
  build_type: string;
  cxx_flags: string;
  generator: string;
}

export interface BinaryPair {
  timing: string;
  memory: string;
}

const exists = (path: string) =>
  access(path).then(
    () => true,
    (error: NodeJS.ErrnoException) => (error.code === "ENOENT" ? false : Promise.reject(error)),
  );

export function sha256(content: string | Buffer): string {
  return createHash("sha256").update(content).digest("hex");
}

export async function fileSha256(path: string): Promise<string> {
  return sha256(await readFile(path));
}

export async function resolveCommit(root: string, ref: string): Promise<string> {
  return command("git", ["rev-parse", "--verify", `${ref}^{commit}`], { cwd: root, capture: true });
}

export async function workingTreeDirty(root: string): Promise<boolean> {
  return Boolean(await command("git", ["status", "--porcelain"], { cwd: root, capture: true }));
}

export async function harnessHash(root: string): Promise<string> {
  const hash = createHash("sha256");
  for (const rel of ["CMakeLists.txt", "bench/CMakeLists.txt", "bench/bench_pyvec.cpp"]) {
    hash.update(rel);
    hash.update("\0");
    hash.update(await readFile(join(root, rel)));
    hash.update("\0");
  }
  return hash.digest("hex");
}

/** Locate an existing local checkout of Google Benchmark to avoid redundant fetches. */
async function findGoogleBenchmarkCache(root: string): Promise<string | undefined> {
  const candidates = [
    join(root, "build/bench-cache/googlebenchmark-src"),
    join(root, "build/release/_deps/googlebenchmark-src"),
    join(root, "build/dev/_deps/googlebenchmark-src"),
  ];
  for (const candidate of candidates) {
    if (await exists(join(candidate, "CMakeLists.txt"))) return candidate;
  }
  return undefined;
}

async function detectCompiler(cxx: string): Promise<{ cxx: string; cxx_version: string }> {
  try {
    const version = (await command(cxx, ["--version"], { capture: true })).split(/\r?\n/)[0] ?? "";
    return { cxx, cxx_version: version };
  } catch {
    return { cxx, cxx_version: "unknown" };
  }
}

async function cmakeConfigureAndBuild(options: {
  sourceDir: string;
  buildDir: string;
  root: string;
  cxx?: string;
  cxxFlags?: string;
}): Promise<{ binaries: BinaryPair; provenance: BuildProvenance }> {
  const cachedGbench = await findGoogleBenchmarkCache(options.root);
  const generator = "Ninja";
  const buildType = "Release";
  const cxx = options.cxx ?? process.env.CXX ?? "c++";
  const cxxFlags = options.cxxFlags ?? process.env.CXXFLAGS ?? "";
  const configureArgs = [
    "-S",
    options.sourceDir,
    "-B",
    options.buildDir,
    "-G",
    generator,
    `-DCMAKE_BUILD_TYPE=${buildType}`,
    "-DPYVEC_BUILD_BENCHMARKS=ON",
    "-DPYVEC_BUILD_TESTS=OFF",
    "-DPYVEC_INSTALL=OFF",
    "-DCMAKE_INTERPROCEDURAL_OPTIMIZATION=OFF",
    ...(cachedGbench ? [`-DFETCHCONTENT_SOURCE_DIR_GOOGLEBENCHMARK=${cachedGbench}`] : []),
    ...(options.cxx ? [`-DCMAKE_CXX_COMPILER=${options.cxx}`] : []),
    ...(cxxFlags ? [`-DCMAKE_CXX_FLAGS=${cxxFlags}`] : []),
  ];
  await command("cmake", configureArgs, { cwd: options.root });
  await command(
    "cmake",
    ["--build", options.buildDir, "--target", "pyvec_bench", "pyvec_bench_mem"],
    { cwd: options.root },
  );

  const fetched = join(options.buildDir, "_deps/googlebenchmark-src");
  const cacheDir = join(options.root, "build/bench-cache/googlebenchmark-src");
  if (!cachedGbench && (await exists(join(fetched, "CMakeLists.txt")))) {
    await mkdir(dirname(cacheDir), { recursive: true });
    await cp(fetched, cacheDir, { recursive: true }).catch(() => undefined);
  }

  const cmakeVersion =
    (await command("cmake", ["--version"], { capture: true })).split(/\r?\n/)[0] ?? "unknown";
  const compiler = await detectCompiler(cxx);
  const ext = process.platform === "win32" ? ".exe" : "";
  return {
    binaries: {
      timing: join(options.buildDir, "bench", `pyvec_bench${ext}`),
      memory: join(options.buildDir, "bench", `pyvec_bench_mem${ext}`),
    },
    provenance: {
      ...compiler,
      cmake_version: cmakeVersion,
      build_type: buildType,
      cxx_flags: cxxFlags,
      generator,
    },
  };
}

/** Build the current working tree's timing and memory benchmark executables. */
export async function buildCurrentBinaries(
  root: string,
  outDir: string,
): Promise<{ binaries: BinaryPair; provenance: BuildProvenance; hashes: BinaryPair }> {
  const buildDir = join(root, "build/bench-release");
  diagnostic("Building current pyvec_bench and pyvec_bench_mem (Release)");
  const { binaries, provenance } = await cmakeConfigureAndBuild({
    sourceDir: root,
    buildDir,
    root,
  });
  const ext = process.platform === "win32" ? ".exe" : "";
  const out: BinaryPair = {
    timing: join(outDir, "binaries", `pyvec_bench${ext}`),
    memory: join(outDir, "binaries", `pyvec_bench_mem${ext}`),
  };
  await mkdir(dirname(out.timing), { recursive: true });
  await cp(binaries.timing, out.timing);
  await cp(binaries.memory, out.memory);
  return {
    binaries: out,
    provenance,
    hashes: {
      timing: await fileSha256(out.timing),
      memory: await fileSha256(out.memory),
    },
  };
}

/** Compile baseline and current revisions (timing + memory) with identical harness and flags. */
export async function buildRevisionPair(options: {
  root: string;
  baseline: string;
  outDir: string;
}): Promise<{
  binaries: { baseline: BinaryPair; current: BinaryPair };
  binaryPaths: { baseline: BinaryPair; current: BinaryPair };
  hashes: { baseline: BinaryPair; current: BinaryPair };
  source: { baseline: string; current: string; harness: string; catalog: string };
  builds: { baseline: BuildProvenance; current: BuildProvenance };
}> {
  const { root, baseline, outDir } = options;
  const currentHeader = await readFile(join(root, "include/pyvec/pyvec.hpp"), "utf8");
  let baselineHeader: string;
  try {
    baselineHeader = await command("git", ["show", `${baseline}:include/pyvec/pyvec.hpp`], {
      cwd: root,
      capture: true,
    });
  } catch (error) {
    throw new Error(
      `Baseline revision ${baseline} does not contain include/pyvec/pyvec.hpp: ${String(error)}`,
    );
  }

  const source = {
    baseline: sha256(baselineHeader),
    current: sha256(currentHeader),
    harness: await harnessHash(root),
    catalog: await fileSha256(join(root, "bench/catalog.toml")),
  };

  const scratch = await mkdtemp(join(tmpdir(), "pyvec-bench-"));
  const srcTree = join(scratch, "src");
  const buildDir = join(scratch, "build");
  try {
    await mkdir(join(srcTree, "include/pyvec"), { recursive: true });
    await mkdir(join(srcTree, "bench"), { recursive: true });
    await cp(join(root, "CMakeLists.txt"), join(srcTree, "CMakeLists.txt"));
    await cp(join(root, "bench/CMakeLists.txt"), join(srcTree, "bench/CMakeLists.txt"));
    await cp(join(root, "bench/bench_pyvec.cpp"), join(srcTree, "bench/bench_pyvec.cpp"));

    const ext = process.platform === "win32" ? ".exe" : "";
    const binaryPaths = {
      baseline: {
        timing: join("binaries/baseline", `pyvec_bench${ext}`),
        memory: join("binaries/baseline", `pyvec_bench_mem${ext}`),
      },
      current: {
        timing: join("binaries/current", `pyvec_bench${ext}`),
        memory: join("binaries/current", `pyvec_bench_mem${ext}`),
      },
    };
    const binaries = {
      baseline: {
        timing: join(outDir, binaryPaths.baseline.timing),
        memory: join(outDir, binaryPaths.baseline.memory),
      },
      current: {
        timing: join(outDir, binaryPaths.current.timing),
        memory: join(outDir, binaryPaths.current.memory),
      },
    };
    await mkdir(dirname(binaries.baseline.timing), { recursive: true });
    await mkdir(dirname(binaries.current.timing), { recursive: true });

    diagnostic(`Building baseline (${baseline.slice(0, 7)}) timing + memory binaries`);
    await writeFile(join(srcTree, "include/pyvec/pyvec.hpp"), baselineHeader);
    const first = await cmakeConfigureAndBuild({ sourceDir: srcTree, buildDir, root });
    await cp(first.binaries.timing, binaries.baseline.timing);
    await cp(first.binaries.memory, binaries.baseline.memory);

    if (source.current === source.baseline) {
      diagnostic("Baseline and current headers are identical; reusing compiled binaries");
      await cp(first.binaries.timing, binaries.current.timing);
      await cp(first.binaries.memory, binaries.current.memory);
    } else {
      diagnostic("Building current working-tree timing + memory binaries");
      await writeFile(join(srcTree, "include/pyvec/pyvec.hpp"), currentHeader);
      await command("cmake", ["--build", buildDir, "--target", "pyvec_bench", "pyvec_bench_mem"], {
        cwd: root,
      });
      await cp(first.binaries.timing, binaries.current.timing);
      await cp(first.binaries.memory, binaries.current.memory);
    }

    return {
      binaries,
      binaryPaths,
      hashes: {
        baseline: {
          timing: await fileSha256(binaries.baseline.timing),
          memory: await fileSha256(binaries.baseline.memory),
        },
        current: {
          timing: await fileSha256(binaries.current.timing),
          memory: await fileSha256(binaries.current.memory),
        },
      },
      source,
      builds: { baseline: first.provenance, current: first.provenance },
    };
  } finally {
    await rm(scratch, { recursive: true, force: true });
  }
}
