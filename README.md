# SwitchOSEmu

A from-scratch Nintendo Switch (Tegra X1 / Horizon OS) emulator written in C. The
goal is to boot **real** Horizon OS firmware (22.5.0) and reach a visible, interactive
first-time Setup screen rendered from the guest's own frames — not an HLE mock-up.

> **No copyrighted data is included in this repository.** Firmware (`SwitchFirmware/`),
> console keys (`prod.keys`), and anything extracted from them (`extracted/`, fonts,
> NCAs) are git-ignored. You must supply your own, dumped from hardware you own.

## Layout

| Path | What it is |
|------|-----------|
| `src/cpu/arm64.c` | Software ARMv8-A interpreter (MMU/page-walk + software TLB) |
| `src/hw/tegra_x1.c` | Tegra X1 SoC model (GIC, clock/power/memory-controller MMIO) |
| `src/hw/maxwell.c` | Maxwell GPU command processor (FIFO + method decode + macro engine) |
| `src/hw/maxwell_draw.c` | Software rasterizer + Maxwell shader interpreter (vertex, geometry and fragment) |
| `src/hw/surface.c` | Block-linear tiling / swizzle math |
| `src/hw/display.c` | SDL window + framebuffer presentation + input |
| `src/boot/loader_probe.c` | Host-as-loader HLE: runs qlaunch/Starter via real guest kernel SVCs; services (vi, nv, hid, audren, pl:u fonts, fsp-srv, set:sys, …) |
| `src/boot/shared_font.c` | BFTTF → TTF/OTTO shared-font decode |
| `include/` | Headers |
| `tests/` | Unit tests (rasterizer, surface, address translation, …) |

## Build

```sh
cmake -S . -B build
cmake --build build
```

## Run

```sh
build/switchos_emu \
  --firmware SwitchFirmware --keys prod.keys --hactool /usr/local/bin/hactool \
  --launch-exefs extracted/hle/starter_exefs --romfs extracted/hle/starter.romfs \
  --shared-font   extracted/hle/nintendo_udsg-r_std_003.bfttf \
  --extended-font extracted/hle/nintendo_ext_003.bfttf \
  --system-version extracted/hle/system_version.bin \
  extracted/pk2
```

Add `--headless` to run without a window.

### Window controls
Use the arrow keys to move the selection, `Return` or keypad `Enter` to select (A), and `Backspace` to go back (B). Press `F1` to attach or detach the virtual Joy-Con, `Home` or `H` for the HOME button, and `Esc` to quit. Click the emulator window to tap the guest touchscreen.

### Diagnostic environment variables
| Var | Effect |
|-----|--------|
| `SWITCHOS_GPU_STATS` | Print per-submission draw counters (submitted / completed / skipped_geom / failed / clears) |
| `SWITCHOS_FPS` | Print rendered FPS |
| `SWITCHOS_NO_GPU_OPT` | Force the strict per-pixel reference rasterizer (no fast paths) — for correctness A/B testing |
| `SWITCHOS_TRACE_SHADERS` / `SWITCHOS_TRACE_SHADER_OUTPUT` / `SWITCHOS_TRACE_VERTEX` | Shader / draw-output / vertex tracing |
| `SWITCHOS_TRACE_TEXTURE` | Log unsupported texture formats |
| `SWITCHOS_PROFILE_FPS` | Report submitted guest frames per second and time spent in GPU emulation, framebuffer conversion and presentation |
| `SWITCHOS_CAPTURE_FRAME=path.bmp` `SWITCHOS_CAPTURE_FRAME_AT=N` | Capture a frame to a BMP |

## Current status

The Setup (language/region) screen renders from the guest's own frames: text (Latin,
Cyrillic, Japanese, and — after the multi-font fix — Simplified/Traditional Chinese and
Korean), panels, separators, page-indicator dots, and the Ⓐ button prompt. Draw-call
counters show **zero** rasterizer draw failures on this screen.

The geometry stage emits the language selection outline, and the texture sampler
decodes its ASTC 4×4 texture. The graphics tests cover geometry output and ASTC
sampling. The language screen remains below the 60 FPS target in the software
renderer.
