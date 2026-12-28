// Shows the results of the last run of .github/workflows/benchmarks.yml, which stores them on the
// benchmark-results branch. Until that exists or when it can't be reached: the copy next to this page.
(async () => {
  const LATEST = "https://raw.githubusercontent.com/TurtolBwoah/Kestrel/benchmark-results/results.json";
  const TOOLS = ["Kestrel", "CMake", "Meson"];  // Kestrel first: phones only show the first columns
  const box = document.getElementById("benchmark-results");
  const load = async url => {
    const r = await fetch(url);
    if (!r.ok) throw new Error(`${url}: ${r.status}`);
    return r.json();
  };
  const el = (tag, text, parent) => {
    const e = document.createElement(tag);
    e.textContent = text;
    return parent.appendChild(e);
  };
  const seconds = s => (s === undefined ? "" : s.toFixed(s < 0.1 ? 3 : s < 10 ? 2 : 1));
  const table = (parent, head, rows) => {
    const t = el("table", "", parent);
    const cells = (row, tag, values) => values.forEach((v, i) => {
      const c = el(tag, v, row);
      if (tag === "th") c.scope = "col";
      if (i) c.style.textAlign = "right";
    });
    cells(el("tr", "", el("thead", "", t)), "th", head);
    const body = el("tbody", "", t);
    rows.forEach(r => cells(el("tr", "", body), "td", r));
  };

  try {
    const data = await load(LATEST).catch(() => load("results.json"));
    const out = document.createElement("div");
    const about = el("p", `Measured on ${data.date}. `, out);
    if (data.url.startsWith("https://github.com/")) el("a", "See the run on GitHub", about).href = data.url;

    const groups = new Map();
    for (const r of data.runs) {
      const title = `${r.system}, ${r.config} build`;
      groups.set(title, [...(groups.get(title) || []), r]);
    }
    for (const [title, runs] of groups) {
      el("h2", title, out);
      el("p", `${runs[0].compiler}, ${runs[0].cores} cores`, out);
      table(out, ["Full build", ...TOOLS, "Kestrel Clang", "Kestrel against CMake"], runs.map(r => [
        r.project, ...[...TOOLS, "Kestrel Clang"].map(t => seconds(r.full[t])), `${(r.full.CMake / r.full.Kestrel).toFixed(1)}× as fast`]));
      const steps = runs.flatMap(r => Object.entries(r.steps).map(([step, v]) =>
        [`${r.project}: ${step.toLowerCase()}`, ...TOOLS.map(t => seconds(v[t]))]));
      if (steps.length) table(out, ["Everyday steps", ...TOOLS], steps);
    }
    box.replaceChildren(...out.childNodes);
  } catch (e) {
    box.textContent = "The results could not be loaded. Reload the page to try again.";
    console.error(e);
  }
})();
