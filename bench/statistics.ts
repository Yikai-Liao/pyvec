// SPDX-License-Identifier: MIT

/** Return the median of a nonempty sample. */
export function median(values: number[]) {
  if (!values.length) throw new Error("cannot summarize an empty sample");
  const sorted = [...values].sort((a, b) => a - b);
  const mid = sorted.length >> 1;
  return sorted.length % 2 ? sorted[mid] : (sorted[mid - 1] + sorted[mid]) / 2;
}

/** Return the geometric mean of positive finite values. */
export function geomean(values: number[]) {
  if (!values.length || values.some((v) => !Number.isFinite(v) || v <= 0))
    throw new Error("geometric mean requires positive values");
  return Math.exp(values.reduce((a, b) => a + Math.log(b), 0) / values.length);
}

/** Practical alert threshold: the entire 99% median interval must fall outside 1 ± 5%. */
export const PRACTICAL_THRESHOLD = 0.05;

/** Summarize adjacent A/B ratios with a distribution-free 99% median interval.
 *
 * Exact binomial tails choose order statistics with at least 99% coverage under
 * independent samples. Fresh process pairs capture process-state variation;
 * correlated host interference and code-placement effects remain outside this model.
 */
export function summarizeRatios(ratios: number[]) {
  if (ratios.length < 10 || ratios.some((v) => !Number.isFinite(v) || v <= 0))
    throw new Error("Expected at least ten positive paired ratios");
  const sorted = ratios.toSorted((a, b) => a - b);
  const n = sorted.length;
  let probability = 2 ** -n;
  let tail = probability;
  let k = 0;
  while (k + 1 < n / 2) {
    const next = (probability * (n - k)) / (k + 1);
    if (2 * (tail + next) > 0.01) break;
    probability = next;
    tail += next;
    k++;
  }
  const low = sorted[k];
  const high = sorted[n - k - 1];
  const verdict: "faster" | "slower" | "within noise" =
    high < 1 - PRACTICAL_THRESHOLD
      ? "faster"
      : low > 1 + PRACTICAL_THRESHOLD
        ? "slower"
        : "within noise";
  return { ratio: median(sorted), low, high, verdict };
}
