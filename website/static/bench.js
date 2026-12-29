// The numbers of the front page and the benchmarks page: the last run of .github/workflows/benchmarks.yml, which stores
// them on the benchmark-results branch, or the copy from when the website was built if that can't be reached.
const RESULTS = "https://raw.githubusercontent.com/TurtolBwoah/Windhover/benchmark-results/results.json";

export async function results() {
  for (const url of [RESULTS, new URL("results.json", import.meta.url)]) {
    try {
      const r = await fetch(url);
      // Runs from before the rename say Kestrel.
      if (r.ok) return JSON.parse((await r.text()).replaceAll('"Kestrel', '"Windhover'));
    } catch { /* try the next one */ }
  }
  throw new Error("no benchmark results");
}

export const seconds = s => (s === undefined ? "" : `${s.toFixed(s < 0.1 ? 3 : s < 10 ? 2 : 1)} s`);

export const el = (tag, text, parent, className = "") => {
  const e = document.createElement(tag);
  e.textContent = text;
  e.className = className;
  return parent.appendChild(e);
};
