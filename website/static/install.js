// Shows the install command of the visitor's system, with buttons for the others. Without this script all of them show.
const box = document.querySelector(".get");
const parts = [...box.querySelectorAll("[data-system]")];
const buttons = parts.map(part => {
  const button = document.createElement("button");
  button.type = "button";
  button.textContent = part.dataset.system;
  button.addEventListener("click", () => show(part));
  return button;
});

function show(part) {
  parts.forEach((p, i) => {
    p.hidden = p !== part;
    buttons[i].setAttribute("aria-pressed", p === part);
  });
}

const systems = document.createElement("div");
systems.className = "systems";
systems.role = "group";
systems.ariaLabel = "Your system";
systems.append(...buttons);
box.prepend(systems);
box.classList.add("picks");

for (const part of parts) {
  const copy = document.createElement("button");
  copy.type = "button";
  copy.className = "copy";
  copy.textContent = "Copy";
  copy.addEventListener("click", async () => {
    try {
      await navigator.clipboard.writeText(part.querySelector("pre").textContent.trim());
      copy.textContent = "Copied";
    } catch {
      getSelection().selectAllChildren(part.querySelector("pre"));
      copy.textContent = "Selected";
    }
    setTimeout(() => { copy.textContent = "Copy"; }, 2000);
  });
  part.querySelector(".code").append(copy);
}

const agent = navigator.userAgent;
show(parts[/Windows/.test(agent) ? 0 : /Macintosh/.test(agent) ? 2 : 1]);
