import { defineConfig } from "astro/config";

// Links are relative (see Page.astro), so no `base` is needed and the site works under any repository name.
export default defineConfig({
  site: process.env.SITE_URL || "https://turtolbwoah.github.io/Windhover",
  outDir: "../site",
  trailingSlash: "always",
  // Astro's default drops the spaces between links that stand on lines of their own.
  compressHTML: true,
});
