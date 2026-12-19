# Building

The game runtime and the launcher are built on Windows with the MSYS2 CLANG64 toolchain. Everything else
the code needs is in this repository (`gpu/third_party/`, `third_party/`).

## Toolchain

Install MSYS2 and, from the CLANG64 shell, the build packages once:

    pacman -S --needed mingw-w64-clang-x86_64-{clang,cmake,ninja,pkgconf,vulkan-headers,vulkan-loader,\
    vulkan-memory-allocator,fmt,boost,robin-map,xxhash,sdl3,zydis,ffmpeg,protobuf,nlohmann-json,\
    openssl,zlib,miniupnpc}

## Game runtime

    bash build.sh

This produces `out/DriveClubGame.exe` without diagnostic capture/profiling code.
For a separate diagnostic executable, use `DC_DIAGNOSTICS=ON bash build.sh`; see
[Runtime diagnostics builds](docs/runtime-diagnostics.md).

For the optional Streamline path used by MFG Unlocker on RTX 20 and 30, build
with `DC_STREAMLINE_SDK=<unpacked Streamline SDK directory> bash build.sh`.
The path uses the headers from [Streamline 2.14.16](https://github.com/NVIDIA-RTX/Streamline/releases/tag/v2.14.16)
and loads the runtime only when an MFG Unlocker mode is selected.

## Release

    bash packaging/package.sh 1.0

This builds the runtime and the launcher, copies the runtime libraries next to them and writes
`release/driveclub-recomp-1.0-win64.zip`. The zip needs nothing installed on the player's machine.

## CI

The Linux workflow needs no MSYS2 on the developer's machine and can be started with
**Run workflow** (`workflow_dispatch`).

- `.github/workflows/appimage.yml` (`ubuntu-24.04`) builds the native Linux runtime with
  `build-linux.sh` (which compiles `src/runtime*.c`) and runs `tools/font_cjk_fallback_test.c`.
  This is the fast compile/regression gate for the HLE sources. The same workflow builds the
  aarch64 AppImage natively on `ubuntu-24.04-arm` (see [AppImage](#appimage)).

`DriveClubGame.exe` is a WIN32-only CMake target that links `onecore`, `bcrypt` and `ws2_32`,
so a native Linux runner cannot produce it; build it locally with `bash build.sh` as described
in [Game runtime](#game-runtime).

### CJK font fallback

`src/runtime_font_fallback.inc` resolves a glyph missing from the game's primary font against a
shared CJK face. The face is loaded once, on the first missing glyph, from the first of:

1. `DC_FONT_CJK_FALLBACK` — an absolute host path or a `/app0/...` guest path; `0` or `off`
   disables the fallback.
2. `/app0/newui/fonts/tradchinese-dfheistdw7-gb.ttf` and the other CJK faces in `newui/fonts`,
   resolved through the game's path translator (so a `mods/` copy is picked up).
3. `mods/newui/fonts/...` or `newui/fonts/...` relative to the working directory, for when the
   guest-side miss cache has already marked `/app0/newui/fonts` as absent.

Run the regression test from the repository root (no game files needed):

    cc -O2 -pthread -I. -Isrc tools/font_cjk_fallback_test.c -lm -o out/font_cjk_fallback_test
    out/font_cjk_fallback_test
    DC_TEST_CJK_FONT=/path/to/a-cjk.ttf out/font_cjk_fallback_test

## macOS (Apple silicon, work in progress)

The macOS build is the Linux runtime built as an **x86_64** program: the game's own code is
x86-64 and runs on the host CPU, which on Apple silicon is Rosetta 2. Every library is x86_64
too. Vulkan is the Khronos loader over MoltenVK.

Host tools (Homebrew, arm64 is fine): `brew install cmake ninja pkg-config nasm glslang boost nlohmann-json`,
plus Rosetta 2 (`softwareupdate --install-rosetta`).

    bash packaging/macos/fetch-deps.sh   # x86_64 dependencies into out/deps-macos, once
    bash build-macos.sh

This produces `out/driveclub-probe`, `out/gpu/libdcgpu.dylib`, `out/driveclub-prepare`,
`out/driveclub-launcher`, and `out/libMoltenVK.dylib` with its `out/MoltenVK_icd.json` (the video
core points the Vulkan loader at the executable's folder on macOS). Check Vulkan with
`out/driveclub-probe --vulkan-only` (set `VK_DRIVER_FILES=out/MoltenVK_icd.json` for this test).

What differs from Linux (`src/compat_macos.h`, force-included into the runtime):

- **Address space.** The macOS kernel holds `[0x0fc0000000, 0x7000000000)` in every process, so the
  PS4 user range starts at `0x7000000000` (still below 1 TiB). The game maps one subsystem at fixed
  addresses from `0x1000000000`, inside that hole; the loader moves the four `movabs` that load the
  base to `0xb000000000` (`probe.c` `patch_app_area`), a range the allocator leaves free. `[0x0400000000, 0x0fc0000000)` and
  `[0x7000000000, 0xfc00000000)` are reserved before `main`, because macOS places the host's own
  mappings low and growing.
- **The runtime heap.** The guest packs host pointers it is handed into 40 bits. glibc's brk heap is
  low; macOS's malloc zones are not. The runtime's `malloc` family goes to a small allocator over
  `[0x0400000000, 0x0800000000)`.
- **Guest TLS.** GS is the pthread TSD on macOS and cannot be moved: the guest TCB lives in a TSD
  slot and the loader rewrites `mov reg, gs:[0]` to `gs:[8*key]`, as it rewrites it to a TEB slot on
  Windows.
- **Signals.** Protection faults on mapped pages arrive as `SIGBUS`; registers come from
  `uc_mcontext->__ss`.
- **The main thread.** Cocoa works on the first thread only: `main` runs the runtime on a second
  thread and keeps the first for the GPU library's window and event loop (`dc_mac_main`).
- epoll is epoll-shim (over kqueue); thread affinity is quality of service.

What differs in the video core, chosen from what the device reports rather than by platform:

- **No `nullDescriptor`.** Empty bindings get zeroed placeholder buffers and 1x1 images in the shape
  the shader declares (`vk_null_resources.h`). `robustBufferAccess2` is optional.
- **No sparse buffers.** The buffer arenas are plain buffers over slices of one lazily committed
  host mapping that shadows the guest address space, imported with `VK_EXT_external_memory_host`;
  residency is bookkeeping only (`buffer.h` `host_shadow_arenas`).
- **Barycentrics.** MoltenVK cannot translate `PerVertexKHR` inputs, so the recompiler takes its
  no-barycentrics path there.

Known gaps: geometry shaders are skipped (Metal has none), and other features MoltenVK lacks
(custom border colors, depth clip enable, attachment feedback loops) are missing.

## Linux (x86_64 and aarch64)

The Linux support comes from the upstream ARM Linux branch
([seregasmith/ARM_linux_driveclub-recomp](https://github.com/seregasmith/ARM_linux_driveclub-recomp),
branch `arm_linux`), which runs the game natively on ARM64 through FEXCore. On x86_64 the game's
code runs on the host CPU: `src/guest_cpu.h` resolves to plain calls in `src/runtime_cpu.c`, and
no FEX library is built. CMake builds `libdcgpu.so`; the loader/HLE runtime is compiled from
`src/` (`src/compat_win.c` is Windows-only). The Win32/WPF launcher is not part of the Linux
build; `driveclub-prepare` (from `launcher/linux/prepare_cli.cpp`, using the portable
`launcher/prepare.cpp`) prepares the game dumps, and the AppImage's `AppRun` starts the runtime
with the prepared files.

On aarch64 (ARM64 handhelds and boards: Snapdragon devices on SteamOS ARM, Armada OS and the like)
the game's x86-64 code runs in FEXCore's JIT, linked into `out/fex/libdccpu.so` from `cpu/` and
the `third_party/FEX` submodule (`git submodule update --init --recursive third_party/FEX`);
the runtime, the GPU library and Vulkan stay native. `build-linux.sh` does this by itself on an
aarch64 machine. On both architectures it also builds `out/driveclub-cpu-selftest`, which checks
the guest CPU's crossings without the game (shipped in the aarch64 AppImage as
`AppRun --cpu-selftest`). FEX needs Clang (`FEX_CC`/`FEX_CXX`, default
`clang`/`clang++`) and uses the fmt it ships with.

Cross-compiling for aarch64 on an x86_64 machine works with `DC_ARCH=aarch64`, `CC`/`CXX` for the
target (e.g. wrappers around `clang --target=aarch64-linux-gnu -fuse-ld=lld`), a
`CMAKE_TOOLCHAIN_FILE` for the CMake parts (with `llvm-ar`/`llvm-ranlib` as `CMAKE_AR`,
`CMAKE_<LANG>_COMPILER_AR` and `CMAKE_RANLIB`, and `CMAKE_CXX_SCAN_FOR_MODULES=OFF`) and
`PKG_CONFIG_LIBDIR` pointing at the target's pkg-config folders, for example in an Ubuntu 24.04
container with the arm64 `-dev` packages (multiarch). `packaging/appimage/fetch-deps.sh` then
cross-builds SDL3 and FFmpeg, and `build-appimage.sh` packs the aarch64 AppImage (`STRIP=llvm-strip`).

### Dependencies

Ubuntu 24.04 or newer:

    sudo apt install build-essential clang cmake ninja-build pkg-config curl ca-certificates \
      libvulkan-dev libfmt-dev libboost-dev libxxhash-dev libzydis-dev \
      libprotobuf-dev protobuf-compiler nlohmann-json3-dev \
      libssl-dev zlib1g-dev libpng-dev libminiupnpc-dev \
      glslang-tools libx11-dev libxext-dev libxrandr-dev libxi-dev \
      libxcursor-dev libxfixes-dev libxinerama-dev libxss-dev libxtst-dev \
      libasound2-dev libpulse-dev libpipewire-0.3-dev \
      libxkbcommon-dev libudev-dev libdrm-dev libwayland-dev wayland-protocols libdecor-0-dev \
      nasm squashfs-tools

Ubuntu 24.04 has no `libsdl3-dev` or `libtsl-robin-map-dev`, and its Vulkan headers are older
than the video core (`VK_KHR_maintenance8`, `VK_EXT_robustness2`). The AppImage dependency
script builds SDL3 (with ALSA/PulseAudio/PipeWire) and a minimal FFmpeg, and installs the
Vulkan headers, robin-map and the Vulkan Memory Allocator header under `out/deps`:

    bash packaging/appimage/fetch-deps.sh

On a distribution that packages SDL3, FFmpeg, the newer Vulkan headers, robin-map and the
Vulkan Memory Allocator header, that step can be skipped; `build-linux.sh` and CMake pick up
whatever `pkg-config` and the CMake package registry find.

### Runtime

    bash build-linux.sh

This produces `out/driveclub-probe`, `out/gpu/libdcgpu.so`, `out/driveclub-prepare` and
`out/driveclub-launcher`. The launcher is the native Linux equivalent of the Windows launcher
(SDL3 + the ImGui already in `gpu/third_party`): it picks the game folders, edits the recomp
settings and patches, prepares the game and starts it. For the AppImage it is the default
entry point; run it directly with `out/driveclub-launcher`, or prepare the dumps headlessly
and start the runtime from a directory that holds `trophies.tsv` (the runtime reads it from
the working directory):

    mkdir -p data
    cp packaging/release/trophies.tsv .
    out/driveclub-prepare --update /path/to/update --base /path/to/base \
      --work data --patches patches/DriveClub.xml
    out/driveclub-probe data/prep/boot-linked.bin --content-profile data/prep/content.bin \
      --patches data/prep/patches.bin --app0 /path/to/update --app0-base /path/to/base \
      --user data/user --mods data/mods --stub-unresolved --timeout 0

The launcher writes the runtime's `DC_*` environment variables (and `camera.ini`,
`picture.ini`, `driveclub.ini`, `patches_enabled.txt`) from its settings and saves them in
`DRIVECLUB_DATA_DIR` (the AppImage uses `data/` beside itself when that folder is writable,
otherwise `~/.local/share/driveclub-recomp`); they are the same options documented in the
README.
`DC_RESTART_COMMAND` lets the in-game settings restart the runtime (the AppImage sets it to
the AppImage itself with `--play`).

#### DLSS

DLSS and DLSS Frame Generation need the DLSS bridge and NVIDIA's NGX libraries next to
`libdcgpu.so`. With a checkout of the [NVIDIA DLSS SDK](https://github.com/NVIDIA/DLSS)
(only `include/` and `lib/Linux_x86_64` are used), point `DC_DLSS_SDK` at it:

    DC_DLSS_SDK=/path/to/DLSS bash build-linux.sh

This also builds `out/gpu/libdriveclub_dlss.so` (from `gpu/dlss_bridge`) and copies
`libnvidia-ngx-dlss.so.*` and `libnvidia-ngx-dlssg.so.*` from the SDK beside it; the AppImage
bundles them when they are there. NGX itself comes from the NVIDIA driver
(`libnvidia-ngx.so.1`, part of the driver's utilities package). Without the bridge the game
keeps FSR and logs `Anti-aliasing: DLSS is not available; using FSR 3.1`.

### AppImage

    bash packaging/appimage/build-appimage.sh 0.4.0

This builds the runtime and the native Linux launcher (unless `SKIP_BUILD=1`), stages an
AppDir and writes `release/driveclub-recomp-0.4.0-<arch>.AppImage` (`x86_64` or `aarch64`) and
its `.sha256`. Running
the AppImage without arguments opens the launcher; `--play` skips it. The launcher keeps its
data in `data/` beside the AppImage when that folder is writable, like the Windows build, and
otherwise in `~/.local/share/driveclub-recomp`. DATA FOLDER > Change... selects another
folder (moving or copying the existing data); the choice is saved in `data-path` beside the
AppImage (or in the XDG config directory for a read-only install). `DRIVECLUB_DATA_DIR`
overrides it; `DRIVECLUB_PORTABLE=1` or a `portable` marker selects `data/` when no folder has
been chosen. It needs
`squashfs-tools` and network access once for the AppImage type-2 runtime (kept in
`out/appimage/`). Useful variables:
`APPIMAGE_COMP` (default `zstd`), `APPIMAGE_ZSTD_LEVEL` (15), `APPIMAGE_BLOCK` (128K) and
`APPIMAGE_RUNTIME` for an already downloaded runtime.

The package bundles SDL3, the minimal FFmpeg, fmt, protobuf, zydis, libpng, the launcher's
ImGui code, its bundled interface font and the C++ runtime. glibc, the Vulkan
loader/ICD/driver, the X11 stack (through XWayland on Wayland desktops), the font stack and the
audio backends stay the host's (bundling them breaks the driver and the desktop). It is built on
Ubuntu 24.04, so it needs glibc 2.39 or newer on the player's machine. On aarch64 the host's
Vulkan driver is Turnip (Mesa) for Adreno GPUs: Mesa 26 lost the device on the Adreno 740 without
the fixes in seregasmith's `packaging/mesa-sm8550` patches; SteamOS ARM's current Mesa (27.0-devel)
runs the game as it is.

`.github/workflows/appimage.yml` builds the AppImage for x86_64 on `ubuntu-24.04` and for aarch64
on `ubuntu-24.04-arm` (natively, FEX from the submodule) for tag pushes
(`v*`), manual runs and pull requests that touch the pipeline, extracts the built AppImage and
smoke-tests it (`--version`, `--selftest`, `--help`, and on aarch64 `--cpu-selftest`), failing on
unresolved shared libraries,
and uploads it as an artifact.

## Graphics driver switches

The game picks these per driver by itself. Set them in the environment of `DriveClub.exe --play` only to compare or work around a driver bug.

| Variable | Default | What it does |
| --- | --- | --- |
| `DC_RELAXED_FLOAT` | on for AMD's Windows driver | Pixel shaders skip the strict denormal and signed zero/inf/nan modes; `0` keeps them, `1` forces them off. |
| `DC_OVER_BUDGET` | off on AMD's Windows driver | `1` lets a memory allocation go past the VRAM budget; by default it goes to system memory, which avoids driver stalls and a GPU reset. |
| `DC_LOOP_CAP` | 4096 | A pixel shader loop stops after this many rounds so a runaway loop cannot hang the GPU; `0` removes the limit. |
| `DC_BARRIER_MERGE` | on | Merges adjacent identical image barriers into one; `0` turns it off. |
| `DC_SPARSE_ALIASED` | on for AMD | Aliased sparse binding for the buffer arenas; `0` / `1` forces it. |

## Finding a stall

These switches show where the frame time goes. They are off unless set, and cost nothing when off. Set them
in the environment of `DriveClub.exe --play`; with `DC_BENCHMARK` (see the README) the race is the same every
time.

- `DC_FRAME_STATS=1`: every 5 seconds the log gets the flip rate and frame-time spread, where the GPU command
  thread waited, the guest reads of GPU-written data (offloaded, early copies made and used), the faults
  emulated and declined, and the label waits.
- `DC_FRAME_LOG=<file>`: one line per flip, the wall-clock time and the interval since the previous flip (ms).
  For the 1% and 0.1% lows and the spikes.
- `DC_FRAME_TRACE=<file>`: one line per flip with where that frame's time went. The columns are named in the
  first line: the PrepareFrame and frames-ahead waits, GPU thread idle time, the submission lock, read faults
  (count, total, the worst thread), write faults, the present, shader compiles, texture evictions, uploads and
  draws.
- `DC_READBACK_LOG=<file>`: one line per guest read that downloads GPU-written data: the faulting instruction
  and address, how long the read waited for the GPU thread, for the submission that wrote the data and for
  the copy, and the shader or copy that wrote it.

A frame that misses its slot shows in the frame log as a long interval. Its line in the frame trace says whether
the time went to read faults (the readback log then names the instruction and the writer), shader compiles,
evictions or the GPU.

## Seamless cubemap filtering

Native Vulkan cube-array sampling is enabled automatically for eligible read-only,
floating-point cubemap resources. This corrects reflection seams caused by filtering each
cube face independently as a 2D-array layer. No environment variable or launch option is
required.

The initial implementation handles normalized explicit-LOD samples (including level 0).
Storage, depth, integer, offset, gather, derivative and mixed/raw uses retain the array path,
as do samplers that disable cube wrapping. The GPU must support `imageCubeArray`; eligible
views must contain complete aligned cube faces. The shader/pipeline cache versions invalidate
older translated shaders and resource layouts, including the earlier opt-in variants.

### Regression checks (MSYS2 CLANG64, from the repository root)

Build the runtime normally with `bash build.sh`, then run:

```sh
clang++ -O2 -std=c++20 tools/native_cube_coords_test.cpp -o out/native_cube_coords_test.exe
out/native_cube_coords_test.exe
clang++ -O2 -std=c++20 -Igpu/third_party/sirit/include \
  -Igpu/third_party/sirit/externals/SPIRV-Headers/include \
  tools/native_cube_shader_test.cpp out/gpu/third_party/sirit/src/libsirit.a \
  -lfmt -o out/native_cube_shader_test.exe
out/native_cube_shader_test.exe out/native_cube_test.spv
spirv-val --target-env vulkan1.1 out/native_cube_test.spv
```

The coordinate test evaluates the production emitter helper against independent cube-face
bases at centers, edges, corners and multiple array indices (2,430 cases). The shader test
uses the same helper in a compute shader with both 2D-array and cube-array sampling, then
validates the generated SPIR-V. These checks require no game files or captured resources.

## Faster release build (profile-guided)

The player release is built with link-time optimization and a recorded profile (`pgo/default.profdata`): `packaging/package.sh` does this by itself when the profile is there. To build it by hand: `DC_PGO=use DC_LTO=ON bash build.sh`. The default `bash build.sh` stays the quick build.

To record a new profile after the code has changed a lot: build with `DC_PGO=generate DC_LTO=ON`, run the game's benchmark and a race or two with your usual settings (the profile is written every 30 seconds into `pgo/`), then merge the `.profraw` files with `llvm-profdata merge -output=pgo/default.profdata pgo/*.profraw`.
