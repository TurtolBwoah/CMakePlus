# gargantuan

[gargantuan](https://github.com/rniraclefire/gargantuan) is a C++23 game engine scripted in Luau.
These files build it, with SDL3, SDL_image, SDL_ttf, Luau, Box3D and Tracy from its `vendor/`
folder, with CMake+ and no CMake.

| File | What it is |
|---|---|
| `cmakeplus.toml` | The build, for the root of a gargantuan checkout |
| `cmakeplus/classgen.cpp` | Host tool that runs gargantuan's `scripts/classgen.luau`, so the Seal runtime is not needed |
| `source-fixes.patch` | Fixes for errors in gargantuan's own C++ at commit 09976c5, which no build tool can get past |

## Building on Linux (Ubuntu 24.04)

```sh
sudo apt-get install glslc pkg-config libfreetype-dev libpng-dev libxext-dev libxrandr-dev \
  libxcursor-dev libxfixes-dev libxi-dev libxss-dev libxtst-dev libxkbcommon-dev libwayland-dev \
  wayland-protocols libegl-dev libgbm-dev libdrm-dev libdecor-0-dev libasound2-dev libpulse-dev \
  libpipewire-0.3-dev libudev-dev libdbus-1-dev

git clone https://github.com/rniraclefire/gargantuan && cd gargantuan
git checkout 09976c5
git submodule update --init
cp -r <cmakeplus>/examples/gargantuan/cmakeplus* .
git apply <cmakeplus>/examples/gargantuan/source-fixes.patch
cmakeplus build -c release
out/release/bin/gargantuan --script examples/wireframe-sphere.luau
```

The program needs a Vulkan driver.

## Building on Windows

Install Visual Studio 2022 with C++, the [Vulkan SDK](https://vulkan.lunarg.com) (for `glslc`) and
vcpkg (set `VCPKG_ROOT`; it builds FreeType). Then run the same commands from `git clone` on in Git
Bash. If `git apply` fails, clone with `git -c core.autocrlf=false clone ...`.

CI builds this on Windows and checks that the program starts, but nobody has looked at its window
there yet.
