# Use it with your editor

## Visual Studio Code, Vim and others with clangd

Every build writes `compile_commands.json`, which clangd reads. Install the clangd extension, build once, and completion and
"go to definition" work.

## Visual Studio

```console
> wind ide vs
```

Then open the folder in Visual Studio. Build runs `wind build`, and F5 debugs any program or test.

## Completion in windhover.toml

Put this on the first line of the file:

```toml
#:schema https://raw.githubusercontent.com/TurtolBwoah/Windhover/main/schemas/windhover-1.schema.json
```

Editors with Taplo (the extension "Even Better TOML" in VS Code) then complete and check every key.

## Compile while you type

An extension for VS Code compiles a file while you edit it, so a build after saving has little left to do. See
[building while you type](small-edits.md#building-while-you-type).
