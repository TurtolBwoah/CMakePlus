// Light or dark, for the pages and the docs: as the system says until somebody presses the button.
// Loaded right after the bar, before the rest of the page is drawn, so that no wrong color flashes.
{
  const KEY = "windhover-theme";
  const system = matchMedia("(prefers-color-scheme: dark)");
  const button = document.querySelector(".site-theme");
  let chosen;
  // Reading or writing fails when the browser blocks storage. The button then works for one page.
  try { chosen = localStorage.getItem(KEY); } catch { /* as above */ }

  const isDark = () => (chosen ? chosen === "dark" : system.matches);
  const show = () => {
    document.documentElement.dataset.theme = isDark() ? "dark" : "light";
    // The docs theme has its own name for it.
    if (document.body.dataset.mdColorScheme) document.body.dataset.mdColorScheme = isDark() ? "slate" : "default";
    button.setAttribute("aria-pressed", isDark());
  };

  button.addEventListener("click", () => {
    chosen = isDark() ? "light" : "dark";
    try { localStorage.setItem(KEY, chosen); } catch { /* as above */ }
    show();
  });
  system.addEventListener("change", show);
  // Another tab, or a page that comes back with the back button.
  addEventListener("storage", e => { if (e.key === KEY) { chosen = e.newValue; show(); } });
  addEventListener("pageshow", e => {
    if (e.persisted) try { chosen = localStorage.getItem(KEY); show(); } catch { /* as above */ }
  });
  button.hidden = false;
  show();
}
