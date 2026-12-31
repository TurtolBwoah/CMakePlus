import { readFileSync } from "node:fs";

// npm runs Astro in website/.
export const site = import.meta.env.SITE.replace(/\/*$/, "/");
export const repo = "https://github.com/" + (process.env.GITHUB_REPOSITORY || "TurtolBwoah/Windhover");
export const version = readFileSync("../CMakeLists.txt", "utf8").match(/project\(windhover VERSION ([\d.]+)/)[1];
// The last results when this was built; bench.js then fetches newer ones.
export const results = JSON.parse(readFileSync("public/static/results.json", "utf8"));
