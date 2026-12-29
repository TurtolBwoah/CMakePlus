import { el, results, seconds } from "./bench.js";

const TOOLS = ["Windhover", "CMake", "Meson"];
const ALL = ["Windhover", "Windhover Clang", "CMake", "Meson"];
const box = document.getElementById("results");

function chart(parent, runs) {
  const c = el("div", "", parent, "chart");
  for (const r of runs) {
    el("h3", r.project, c);
    const slowest = Math.max(...ALL.map(t => r.full[t] ?? 0));
    for (const tool of ALL.filter(t => r.full[t])) {
      const own = tool.startsWith("Windhover") ? "own" : "";
      el("div", tool === "Windhover Clang" ? "with its own Clang" : tool, c, own);
      el("div", seconds(r.full[tool]), c, `bar ${own}`).style.setProperty("--w", `${r.full[tool] / slowest * 100}%`);
    }
  }
}

function table(parent, head, rows) {
  const t = el("table", "", el("div", "", parent, "scroll"), "numbers");
  const row = el("tr", "", el("thead", "", t));
  head.forEach(h => { el("th", h, row).scope = "col"; });
  const body = el("tbody", "", t);
  for (const r of rows) {
    const line = el("tr", "", body);
    r.forEach(v => el("td", v, line));
  }
}

try {
  const data = await results();
  const out = document.createElement("div");
  const about = el("p", `Measured on ${new Date(data.date).toLocaleDateString("en-GB", { day: "numeric", month: "long", year: "numeric", timeZone: "UTC" })}. `, out);
  if (data.url.startsWith("https://github.com/")) el("a", "See the run on GitHub", about).href = data.url;
  const groups = new Map();
  for (const r of data.runs) {
    const title = `${r.system}, ${r.config} build`;
    groups.set(title, [...(groups.get(title) ?? []), r]);
  }
  for (const [title, runs] of groups) {
    el("h2", title, out);
    el("p", `${runs[0].compiler}, ${runs[0].cores} cores`, out, "small");
    chart(out, runs);
    const steps = runs.flatMap(r => Object.entries(r.steps).map(([step, v]) => [`${r.project}: ${step.toLowerCase()}`, ...TOOLS.map(t => seconds(v[t]))]));
    if (steps.length) {
      el("h3", "Everyday steps", out);
      table(out, ["", ...TOOLS], steps);
    }
  }
  box.replaceChildren(...out.childNodes);
} catch (e) {
  box.textContent = "The results could not be loaded. Reload the page to try again.";
  console.error(e);
}
