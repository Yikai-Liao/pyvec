// SPDX-License-Identifier: MIT

import type { NameCell } from "./plot/layout.ts";
import type { Tone } from "./plot/rows.ts";

export interface SamplingBudget {
  samples: number;
  warmupSeconds: number;
  minTimeSeconds: number;
}

export const SAMPLING = {
  fast: { samples: 13, warmupSeconds: 0.03, minTimeSeconds: 0.02 },
  medium: { samples: 13, warmupSeconds: 0.03, minTimeSeconds: 0.03 },
  slow: { samples: 11, warmupSeconds: 0.02, minTimeSeconds: 0.04 },
} as const satisfies Record<string, SamplingBudget>;

export type BudgetTier = keyof typeof SAMPLING;

export const GROUPS = {
  scan: { title: "SCAN & ACCESS", order: 0 },
  alloc: { title: "ALLOCATION & PROMOTION", order: 1 },
  handles: { title: "HANDLES & SLICING", order: 2 },
  reorder: { title: "SLOT REORDERING", order: 3 },
  mutate: { title: "MUTATION & CHURN", order: 4 },
  memory: { title: "MEMORY & RECLAMATION", order: 5 },
} as const;

/** Existing baseline cases measured once on the current binary for same-host relative speed. */
export const STD_VECTOR_REFS = {
  scan: "baseline/scan-note/std-vector/100000",
  packNote: "baseline/pack-note/std-vector/100000",
  copyOutNote: "baseline/copy-out-note/std-vector/100000",
  sort: "baseline/sort-note/std-vector/100000",
  pushBack: "baseline/push-back-note/std-vector/100000",
  makeShared: "baseline/construct-handle/std-make-shared/100000",
} as const;

export type GroupId = keyof typeof GROUPS;

export interface CaseEntry {
  id: string;
  group: GroupId;
  label: string;
  detail: string;
  budget: BudgetTier;
}

/** Curated PR regression suite: 32 PyVec cases, with 6 std reference cases measured separately. */
export const PR_CASES: readonly CaseEntry[] = [
  {
    id: "scan/flat/100000",
    group: "scan",
    label: "Flat scan",
    detail: "100,000 Notes (12 B)",
    budget: "fast",
  },
  {
    id: "scan/paged/100000",
    group: "scan",
    label: "Paged scan",
    detail: "100,000 Notes (4 KiB pages)",
    budget: "fast",
  },
  {
    id: "scan/indirect-shuffled/100000",
    group: "scan",
    label: "Indirect scan (shuffled)",
    detail: "100,000 Notes",
    budget: "fast",
  },
  {
    id: "scan/indirect-edited/100000",
    group: "scan",
    label: "Scan (indirect, edited)",
    detail: "100,000 Notes",
    budget: "fast",
  },
  {
    id: "scan/indirect-edited-flattened/100000",
    group: "scan",
    label: "Scan (indirect, edited, then flattened)",
    detail: "100,000 Notes",
    budget: "fast",
  },
  {
    id: "scan/pack-flat/100000",
    group: "scan",
    label: "Pack scan (flat)",
    detail: "100,000 Notes to packed events",
    budget: "fast",
  },
  {
    id: "scan/pack-paged/100000",
    group: "scan",
    label: "Pack scan (paged)",
    detail: "100,000 Notes to packed events",
    budget: "fast",
  },
  {
    id: "scan/pack-indirect-edited/100000",
    group: "scan",
    label: "Pack scan (indirect, edited)",
    detail: "100,000 Notes to packed events",
    budget: "fast",
  },
  {
    id: "scan/copy-out-flat/100000",
    group: "scan",
    label: "Copy out (flat)",
    detail: "100,000 Notes to std::vector",
    budget: "fast",
  },
  {
    id: "scan/copy-out-paged/100000",
    group: "scan",
    label: "Copy out (paged)",
    detail: "100,000 Notes to std::vector",
    budget: "fast",
  },
  {
    id: "scan/copy-out-indirect-edited/100000",
    group: "scan",
    label: "Copy out (indirect, edited)",
    detail: "100,000 Notes to std::vector",
    budget: "fast",
  },
  {
    id: "scan/indirect-external/50000",
    group: "scan",
    label: "Indirect scan (external)",
    detail: "50,000 pinned Notes",
    budget: "fast",
  },
  {
    id: "alloc/push-back-flat/100000",
    group: "alloc",
    label: "push_back (flat)",
    detail: "100,000 Notes (reserved)",
    budget: "fast",
  },
  {
    id: "alloc/push-back-paged/100000",
    group: "alloc",
    label: "push_back (paged)",
    detail: "100,000 Notes (4 KiB pages)",
    budget: "medium",
  },
  {
    id: "alloc/make-pinned/100000",
    group: "alloc",
    label: "make_handle<Note>",
    detail: "100,000 handles (4 KiB slab)",
    budget: "medium",
  },
  {
    id: "alloc/promote-note/100000",
    group: "alloc",
    label: "Promote flat → paged",
    detail: "100,000 Notes (12 B inline)",
    budget: "medium",
  },
  {
    id: "alloc/promote-record/10000",
    group: "alloc",
    label: "Promote flat → paged (96 B)",
    detail: "10,000 Records (Cell path)",
    budget: "slow",
  },
  {
    id: "handles/extend-shared/50000",
    group: "handles",
    label: "extend_shared bulk",
    detail: "50,000 pinned Notes",
    budget: "medium",
  },
  {
    id: "handles/slice-shared/100000",
    group: "handles",
    label: "slice_shared (step 1)",
    detail: "50,000 of 100,000 Notes",
    budget: "medium",
  },
  {
    id: "handles/slice-shared-strided/100000",
    group: "handles",
    label: "slice_shared (step 2)",
    detail: "50,000 of 100,000 Notes",
    budget: "medium",
  },
  {
    id: "handles/replace-slice/50000",
    group: "handles",
    label: "replace_slice_shared",
    detail: "10,000 middle slots",
    budget: "slow",
  },
  {
    id: "reorder/sort-flat-note/100000",
    group: "reorder",
    label: "sort (flat Note)",
    detail: "100,000 random Notes",
    budget: "slow",
  },
  {
    id: "reorder/sort-paged-note/100000",
    group: "reorder",
    label: "sort (paged Note)",
    detail: "100,000 random Notes",
    budget: "slow",
  },
  {
    id: "reorder/sort-indirect-edited/100000",
    group: "reorder",
    label: "Sort (indirect, edited)",
    detail: "100,000 nearly sorted Notes",
    budget: "slow",
  },
  {
    id: "reorder/sort-paged-record/20000",
    group: "reorder",
    label: "sort (paged 96 B Record)",
    detail: "20,000 random Records",
    budget: "slow",
  },
  {
    id: "mutate/erase-if-paged/100000",
    group: "mutate",
    label: "erase_if (50% removed)",
    detail: "100,000 paged Notes",
    budget: "slow",
  },
  {
    id: "flatten/indirect-edited/100000",
    group: "mutate",
    label: "Flatten (indirect, edited)",
    detail: "100,000 time-sorted Notes with edits",
    budget: "slow",
  },
  {
    id: "mutate/edit-paged/100000",
    group: "mutate",
    label: "Edit paged (insert/erase/append)",
    detail: "100,000 time-sorted Notes",
    budget: "slow",
  },
  {
    id: "mutate/churn-indirect/20000",
    group: "mutate",
    label: "pop_shared + push_back_shared",
    detail: "4,000 ops on 20,000 Notes",
    budget: "medium",
  },
  {
    id: "mutate/deep-copy-indirect/100000",
    group: "mutate",
    label: "Deep copy (indirect → flat)",
    detail: "100,000 shuffled Notes",
    budget: "medium",
  },
  {
    id: "memory/footprint-paged/100000",
    group: "memory",
    label: "Paged footprint",
    detail: "100,000 Notes retained",
    budget: "medium",
  },
  {
    id: "memory/reclaim-slice/100000",
    group: "memory",
    label: "Slice page reclamation",
    detail: "25,000 of 100,000 kept",
    budget: "medium",
  },
];

export const PR_PRESETS: Record<"smoke" | "local" | "pr", readonly string[]> = {
  smoke: [
    "scan/flat/100000",
    "scan/paged/100000",
    "alloc/make-pinned/100000",
    "reorder/sort-paged-note/100000",
    "memory/footprint-paged/100000",
    "memory/reclaim-slice/100000",
  ],
  local: [
    "scan/flat/100000",
    "scan/paged/100000",
    "scan/indirect-shuffled/100000",
    "alloc/make-pinned/100000",
    "alloc/promote-note/100000",
    "handles/extend-shared/50000",
    "reorder/sort-paged-note/100000",
    "mutate/erase-if-paged/100000",
    "memory/footprint-paged/100000",
    "memory/reclaim-slice/100000",
  ],
  pr: PR_CASES.map((c) => c.id),
};

export const IMPLEMENTATIONS = {
  "pyvec-flat": { label: "PyVec (flat)", detail: "contiguous std::vector<T>", tone: "primary" },
  "pyvec-paged": { label: "PyVec (paged)", detail: "4 KiB inline pages", tone: "alternate" },
  "pyvec-indirect-ordered": {
    label: "PyVec (indirect, ordered)",
    detail: "slot table in page order",
    tone: "secondary",
  },
  "pyvec-indirect-shuffled": {
    label: "PyVec (indirect, shuffled)",
    detail: "slot table after sort",
    tone: "secondary",
  },
  "pyvec-indirect-edited": {
    label: "PyVec (indirect, edited)",
    detail: "slot table after edits",
    tone: "secondary",
  },
  "pyvec-pinned": {
    label: "pyvec::make_handle",
    detail: "4 KiB thread-local page",
    tone: "primary",
  },
  "pyvec-extend-shared": {
    label: "PyVec::extend_shared",
    detail: "batched shared insert",
    tone: "primary",
  },
  "pyvec-slice-shared": {
    label: "PyVec::slice_shared",
    detail: "shared slice (step 1)",
    tone: "primary",
  },
  "std-vector": {
    label: "std::vector<T>",
    detail: "contiguous, unstable refs",
    tone: "comparison",
  },
  "std-deque": { label: "std::deque<T>", detail: "chunked, no handles", tone: "comparison" },
  "std-vector-shared": {
    label: "std::vector<shared_ptr<T>>",
    detail: "heap alloc per element",
    tone: "comparison",
  },
  "std-make-shared": {
    label: "std::make_shared<T>",
    detail: "1 heap alloc per handle",
    tone: "comparison",
  },
} as const satisfies Record<string, { label: string; detail: string; tone: Tone }>;

export type ImplId = keyof typeof IMPLEMENTATIONS;

export interface WorkloadEntry {
  id: string;
  title: string;
  guide: string;
  reference: ImplId;
  referenceLabel: string;
  primary: ImplId;
  n: number;
  implementations: readonly ImplId[];
}

export const WORKLOADS: readonly WorkloadEntry[] = [
  {
    id: "scan-note",
    title: "Sequential scan (100,000 Notes · 12 B)",
    guide: "Speed normalized to std::vector<Note> (1×) · higher is faster",
    reference: "std-vector",
    referenceLabel: "std::vector<Note>",
    primary: "pyvec-paged",
    n: 100_000,
    implementations: [
      "std-vector",
      "pyvec-flat",
      "pyvec-paged",
      "std-deque",
      "pyvec-indirect-ordered",
      "pyvec-indirect-shuffled",
      "pyvec-indirect-edited",
      "std-vector-shared",
    ],
  },
  {
    id: "push-back-note",
    title: "Append values (100,000 Notes · 12 B)",
    guide: "Speed normalized to std::vector<Note> (1×) · flat fast path, paged, and shared_ptr",
    reference: "std-vector",
    referenceLabel: "std::vector<Note>",
    primary: "pyvec-flat",
    n: 100_000,
    implementations: ["std-vector", "pyvec-flat", "pyvec-paged", "std-vector-shared"],
  },
  {
    id: "construct-handle",
    title: "Stable handle construction (100,000 Notes)",
    guide: "Speed normalized to std::make_shared<Note> (1×) · higher is faster",
    reference: "std-make-shared",
    referenceLabel: "std::make_shared",
    primary: "pyvec-pinned",
    n: 100_000,
    implementations: ["pyvec-pinned", "std-make-shared"],
  },
  {
    id: "sort-note",
    title: "Stable sort (100,000 Notes · 12 B)",
    guide: "Speed normalized to std::vector<Note> (1×) · flat vs paged slot-ID vs shared_ptr",
    reference: "std-vector",
    referenceLabel: "std::vector<Note>",
    primary: "pyvec-flat",
    n: 100_000,
    implementations: ["std-vector", "pyvec-flat", "pyvec-paged", "std-vector-shared"],
  },
  {
    id: "sort-record",
    title: "Stable sort (20,000 Records · 96 B)",
    guide: "Speed normalized to std::vector<Record> (1×) · slot-ID sort vs moving 96 B values",
    reference: "std-vector",
    referenceLabel: "std::vector<Record>",
    primary: "pyvec-paged",
    n: 20_000,
    implementations: ["pyvec-paged", "std-vector-shared", "pyvec-flat", "std-vector"],
  },
  {
    id: "append-shared",
    title: "Append shared handles (50,000 pinned Notes)",
    guide: "Speed normalized to std::vector<shared_ptr<Note>> (1×) · higher is faster",
    reference: "std-vector-shared",
    referenceLabel: "vector<shared_ptr>",
    primary: "pyvec-extend-shared",
    n: 50_000,
    implementations: ["std-vector-shared", "pyvec-extend-shared"],
  },
  {
    id: "slice-shared",
    title: "Shared contiguous slice (50,000 of 100,000 Notes)",
    guide: "Speed normalized to std::vector<shared_ptr<Note>> (1×) · higher is faster",
    reference: "std-vector-shared",
    referenceLabel: "vector<shared_ptr>",
    primary: "pyvec-slice-shared",
    n: 100_000,
    implementations: ["std-vector-shared", "pyvec-slice-shared"],
  },
];

const casesById = new Map(PR_CASES.map((c) => [c.id, c]));
const workloadsById = new Map(WORKLOADS.map((w) => [w.id, w]));

export function caseEntry(id: string): CaseEntry {
  const entry = casesById.get(id);
  if (!entry) throw new Error(`Unknown benchmark case: ${id}`);
  return entry;
}

export function caseSection(id: string) {
  const entry = casesById.get(id);
  return entry ? GROUPS[entry.group] : { title: "OTHER", order: 999 };
}

export function caseName(id: string): NameCell {
  const entry = casesById.get(id);
  return entry
    ? { input: entry.label, sub: entry.detail, tag: "" }
    : { input: id, sub: "", tag: "" };
}

export function caseSampling(id: string): SamplingBudget {
  return SAMPLING[casesById.get(id)?.budget ?? "medium"];
}

export function workloadEntry(id: string): WorkloadEntry {
  const entry = workloadsById.get(id);
  if (!entry) throw new Error(`Unknown baseline workload: ${id}`);
  return entry;
}

export function baselineCaseId(workload: string, impl: ImplId, n: number) {
  return `baseline/${workload}/${impl}/${n}`;
}

export function resolvePrCases(options: {
  preset?: keyof typeof PR_PRESETS;
  groups?: string[];
  filter?: string;
}): string[] {
  let ids: string[];
  if (options.groups?.length) {
    const allowed = new Set(options.groups);
    for (const g of allowed) {
      if (!(g in GROUPS)) throw new Error(`Unknown group: ${g}`);
    }
    ids = PR_CASES.filter((c) => allowed.has(c.group)).map((c) => c.id);
  } else {
    ids = [...PR_PRESETS[options.preset ?? "pr"]];
  }
  if (options.filter) {
    const re = new RegExp(options.filter);
    ids = ids.filter((id) => re.test(id));
  }
  if (!ids.length) throw new Error("No benchmark cases matched selection");
  return ids;
}

export function resolveBaselineCases(workloadIds?: string[]): string[] {
  const selected = workloadIds?.length ? workloadIds.map(workloadEntry) : WORKLOADS;
  return selected.flatMap((w) => w.implementations.map((impl) => baselineCaseId(w.id, impl, w.n)));
}
