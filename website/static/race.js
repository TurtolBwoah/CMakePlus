import { results, seconds } from "./bench.js";

const race = document.querySelector(".race");
const [what, project, system] = race.querySelectorAll("select");
const again = race.querySelector("button");
const speedText = race.querySelector(".speed");
const lanes = [...race.querySelectorAll(".fill")].map(fill => ({ tool: fill.dataset.tool, fill, time: race.querySelector(`.time[data-tool="${fill.dataset.tool}"]`) }));
const still = matchMedia("(prefers-reduced-motion: reduce)");
let runs, frame;
// The first race waits until all bars are on the screen, a little above its lower edge.
const view = new IntersectionObserver(entries => { if (entries.at(-1).intersectionRatio >= .99) start(true); }, { threshold: .99, rootMargin: "0px 0px -12% 0px" });

// One cell per source file, compiled in a random order. After an edit only a part of them is.
const wall = race.querySelector(".files");
const panel = race.querySelector(".panel");
let files = [], compiled = 0;
function compile(share) {
  compiled = share;
  for (const { cell, turn, under } of files) {
    const done = turn < share;
    cell.className = (done ? "done" : "") + (under ? " under" : "");
    cell.textContent = done ? ".o" : ".cpp";
  }
}

// As many cells as fill the wall, without text where the panel would cut it off.
new ResizeObserver(() => {
  const area = wall.getBoundingClientRect(), box = panel.getBoundingClientRect();
  const style = getComputedStyle(wall);
  const columns = style.gridTemplateColumns.split(" ").length;
  const width = area.width / columns, height = parseFloat(style.gridAutoRows);
  const count = columns * Math.ceil(area.height / height);
  while (files.length > count) files.pop().cell.remove();
  while (files.length < count) files.push({ cell: wall.appendChild(document.createElement("span")), turn: Math.random() });
  files.forEach((file, i) => {
    const x = area.left + i % columns * width, y = area.top + Math.floor(i / columns) * height;
    file.under = x < box.right && x + width > box.left && y < box.bottom && y + height > box.top;
  });
  compile(compiled);
}).observe(race);

function times() {
  const [config, step] = what.value.split("/");
  const run = runs.find(r => r.project === project.value && r.system === system.value && r.config === config);
  return step ? run?.steps[step] : run?.full;
}

function start(animate) {
  if (animate) view.disconnect();
  cancelAnimationFrame(frame);
  const t = times();
  if (!t) return;
  const slowest = Math.max(...lanes.map(l => t[l.tool]));
  const others = lanes.filter(l => l.tool !== "Windhover");
  const full = runs.find(r => r.project === project.value && r.system === system.value && r.config === "debug").full.Windhover;
  const kept = what.value.includes("/") ? 1 - t.Windhover / full : 0;
  const show = now => {
    compile(kept + (1 - kept) * Math.min(now / t.Windhover, 1));
    lanes.forEach(l => {
      const done = Math.min(now, t[l.tool]);
      l.fill.style.setProperty("--w", `${done / slowest * 100}%`);
      l.time.textContent = done < t[l.tool] ? `${done.toFixed(1)} s` : seconds(t[l.tool]);
    });
  };
  // Nobody wants to wait for the real thing: at most 7 seconds.
  const speed = [1, 2, 5, 10, 20, 50, 100, 200].find(s => slowest / s <= 7) ?? 500;
  if (still.matches) { speedText.textContent = ""; show(slowest); return; }
  if (!animate) { show(0); return; }
  const played = speed > 1 ? `Played ${speed} times faster than it was.` : "Played at real speed.";
  let begin;
  const tick = ms => {
    begin ??= ms;
    const now = (ms - begin) / 1000 * speed;
    show(now);
    const waiting = others.filter(l => now < t[l.tool]).map(l => l.tool);
    speedText.textContent = now >= t.Windhover && waiting.length ? `Windhover is done. Still waiting for ${waiting.join(" and ")}.` : played;
    if (now < slowest) frame = requestAnimationFrame(tick);
  };
  frame = requestAnimationFrame(tick);
}

runs = (await results()).runs;
for (const s of [project, system, what]) { s.disabled = false; s.addEventListener("change", () => start(true)); }
again.hidden = false;
again.addEventListener("click", () => start(true));
start(false);
view.observe(race.querySelector(".lanes"));
