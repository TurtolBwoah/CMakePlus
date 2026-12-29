import { results, seconds } from "./bench.js";

const race = document.querySelector(".race");
const [what, project, system] = race.querySelectorAll("select");
const again = race.querySelector("button");
const speedText = race.querySelector(".speed");
const lanes = [...race.querySelectorAll(".fill")].map(fill => ({ tool: fill.dataset.tool, fill, time: race.querySelector(`.time[data-tool="${fill.dataset.tool}"]`) }));
const still = matchMedia("(prefers-reduced-motion: reduce)");
let runs, frame;

function times() {
  const [config, step] = what.value.split("/");
  const run = runs.find(r => r.project === project.value && r.system === system.value && r.config === config);
  return step ? run?.steps[step] : run?.full;
}

function start(animate) {
  cancelAnimationFrame(frame);
  const t = times();
  if (!t) return;
  const slowest = Math.max(...lanes.map(l => t[l.tool]));
  const others = lanes.filter(l => l.tool !== "Windhover");
  const show = now => lanes.forEach(l => {
    const done = Math.min(now, t[l.tool]);
    l.fill.style.setProperty("--w", `${done / slowest * 100}%`);
    l.time.textContent = done < t[l.tool] ? `${done.toFixed(1)} s` : seconds(t[l.tool]);
  });
  // Nobody wants to wait for the real thing: at most 7 seconds.
  const speed = [1, 2, 5, 10, 20, 50, 100, 200].find(s => slowest / s <= 7) ?? 500;
  if (!animate || still.matches) { speedText.textContent = ""; show(slowest); return; }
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
start(true);
