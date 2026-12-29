# Where files go

| Path | Content |
|---|---|
| `out/<config>/bin/` | Programs, tests and DLLs (`.so` files on Linux) |
| `out/<config>/lib/` | Static libraries and import libraries |
| `out/<config>/obj/<target>/` | Object files |
| `out/<config>/gen/<target>/` | Generated sources and headers |
| `out/vcpkg_installed/` | vcpkg packages |
| `.windhover/` | Windhover's notes about the project |
| `compile_commands.json` | How each file is compiled, for clangd and other tools |

`<config>` is `debug` or `release`, or a [configuration of your own](manifest.md#configsname).

You can delete `out/` and `.windhover/` at any time. The only thing you lose is the [options](scripting.md#options) that you set
with `-D`. Keep both out of Git:

```text
# .gitignore
out/
.windhover/
```
