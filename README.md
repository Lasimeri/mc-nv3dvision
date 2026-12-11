# mc-nv3dvision

Stereoscopic 3D Fabric client mod for **Minecraft 26.3** (Java 25, RenderPearl OpenGL 3.3 Core on Linux EGL/Wayland) with a native pure-C presenter and **NVIDIA 3D Vision 2** USB IR pyramid driver (`P854`, `0955:7003 -> 0955:0007`, `P1431` active shutter glasses).

Compatible with **Sodium** (`EGL_KHR_create_context_no_error` / `GL_CONTEXT_FLAGS=0x9` shared-context matching) and **Iris** (per-eye `Camera` position and frustum duck injection).

## The display is the master clock

Shutter glasses are correct only when the lens that opens matches the image that is on the panel at that moment. The instant a client calls `eglSwapBuffers` does not say when its frame reaches the panel: the compositor adds its own, varying, delay. Since v4.7.0 the mod asks the compositor for the display instant of every frame it commits (`wp_presentation` feedback, the kernel's page-flip completion time) and derives the emitter timing and the eye parity from those instants.

Measured on KWin 6.8.3, NVIDIA 620.73.04, 3840x2160 with variable refresh enabled, 2026-12-09 (`tools/swapprobe.c`, 20 s runs, v4.6.1 driver):

| | CPU-paced 96 Hz commits | one frame per compositor cycle |
|---|---|---|
| commit to display latency | 0.7 to 8.0 ms, drifting | constant to within tens of microseconds |
| display intervals within 1.5% of nominal (idle / 90% GPU load) | 48.3% / 5.5% | 100.0% / 99.3% |
| on-screen time, one eye against the other, per second (90% load) | -7.66% .. -2.81% | -0.25% .. +0.14% |

Under variable refresh KWin flips as soon as its own composite pass finishes, so commits paced on the CPU clock are displayed at irregular intervals. At the panel's own rate the mode's minimum frame time pins every flip. The default is therefore one frame per compositor cycle.

## Architecture

1. **Thread 1 (Minecraft Render Thread, surfaceless `EGL_NO_SURFACE`):**
   - Renders Left and Right eyes from a frozen cyclopean camera pose using reversed-Z-invariant asymmetric off-axis frustum shear (`m20`).
   - Implements NVIDIA 3D Vision Developer Guide geometry rules (`GDC 2011` `<= 6.5%` Real Eye Separation cap, `NVISION08` eye-space affine first-person hand stereo, `BPG-05394` EMA-smoothed Laser-Sight 3D crosshair).
   - Publishes `(texL, texR)` into a triple-buffered RenderPearl GL texture ring with a non-blocking `GLsync` fence, then waits for the presenter's Left-eye boundary (24 FPS on the 143.99 Hz mode: 3 stereo pairs per game frame).
2. **Thread 2 (Native C `nv3d_present_thread`, `SCHED_RR` prio 15, owns Minecraft's `EGLSurface`):**
   - Presents one frame per compositor cycle with strictly alternating eyes and requests `wp_presentation` feedback for each commit.
   - Feeds every display instant to the display PLL (`nv3d_display_hint`). Slots count commits, so slot parity is content parity; a late flip, a missed vblank or a discarded commit re-anchors the PLL on the measured instant.
   - Renders `Col-Shut1px`, `Col-Shut2px`, `Full-Shut` or `Full-SBS` with optional linear-RGB crosstalk cancellation and a native-resolution `L / R` calibration card.
3. **Thread 3 (Native C `nv3d_pacer`, `SCHED_RR` prio 20, `libusb-1.0`):**
   - Sends the `0xAA` sync packets on the display PLL's timeline, decimated to 30..60 Hz so the FX2LP Timer 2 free-runs at `Z` and each packet is a phase nudge.
   - The firmware (read from its disassembly, `tools/fx2dis.c`) applies the first 66 packets after a timing-block write unclamped and clamps every later nudge to 64 ticks (5.33 us). With one packet every 2nd or 3rd period it never adapts its own period, so a `Z` error above 256 ppm (at 48 packets/s) makes the shutters slide. Every confirmed step of the display timeline therefore rewrites the timing block (unclamped acquisition, commanded eye forced), and `Z` follows the display period measured from clean runs of frames, never an integral of phase errors (v4.7.0 used one: late flips dragged it up to 1,227 ppm off).

Without a Wayland surface or `wp_presentation` the driver falls back to the swap-time PLL of earlier versions and the HUD shows `[!NO-DISPLAY-FEEDBACK]`.

## Default Configuration (`v4.7.4+mc26.3`, `schemaVersion = 17`)

- **Presentation:** display-locked (`vrrSyncHz = 0`), one frame per compositor cycle at the mode's own rate. The default target is the 3840x2160@143.99 mode: 72 Hz per eye, `0xAA` sync packet every 3rd refresh = 48 Hz.
- **Game frame-rate:** `targetGameFps = 24.0`, 3 stereo pairs (6 refreshes) per game frame. On a 120 Hz class mode the same build gives 60 Hz per eye, sync at 60 Hz, and `/stereo3d fps 30` restores an exact 2:1.
- **Refresh rate:** the mod follows whatever mode the display is in and does not set it. Select the mode in the desktop's display settings (for KDE: `kscreen-doctor output.<NAME>.mode.<ID>`).
- **Eye polarity:** `swapEyes = true` by default (`F7` toggles).
- **Optical mode:** `Col-Shut1px` (`colMode = 0`), `xtalk = 0%`, `phaseUs = 5600`, `shutterUs = 1200`. The phase is the start of the lens window after the display instant of that eye's frame; tune it by eye with `;` / `'` and the `F9` calibration card.
- **Stereo camera:** `ipdBlocks = 0.16`, `convergenceBlocks = 2.0`, `handStereo = true`, `crosshair3d = true`.

A `vrrSyncHz` of 30..180 (`/stereo3d vrr <hz>`) paces commits on the CPU clock instead. The compositor then chooses the display instants; the display PLL follows their average, the scatter remains.

## Firmware Requirement (`nvstusb.fw`)

NVIDIA's proprietary FX2LP RAM firmware (`nvstusb.fw`) is **not distributed** in this repository.

- If your emitter is already booted as `0955:0007`, the mod connects without needing the firmware file.
- To cold-boot an uninitialized `0955:7003` pyramid automatically, extract your own `nvstusb.fw` from NVIDIA's 3D Vision USB controller driver package and either:
  - Place it at `~/.minecraft/config/nv3dvision/nvstusb.fw`, or
  - Pass `NVST_FW=/path/to/nvstusb.fw ./build.sh` when building locally.

Ensure your user has USB write permissions (`udev` rule for `0955:7003` and `0955:0007`).

## Build & Install (Linux)

Requirements:
- Java 25 JDK (`JDK=/usr/lib/jvm/java-25-openjdk` by default)
- `gcc`, `libusb-1.0`, `libwayland-client`, EGL/OpenGL headers and libraries
- Minecraft `26.3` with Fabric Loader `>= 0.20.1` and Fabric API installed in `$MC_DIR` (`$HOME/.minecraft` by default)

```bash
./build.sh
cp dist/nv3dvision-4.7.4+mc26.3.jar ~/.minecraft/mods/
```

Environment overrides supported by `build.sh`: `JDK`, `MC_DIR`, `MC_JAR`, `FAPI_JAR`, `NVST_FW`.

## Measuring instead of believing (`tools/`)

| Tool | What it decides |
|---|---|
| `tools/swapprobe.c` | Loads any build of `libnv3d_mc.so` unmodified, plays the game's part under a calibrated GPU load, and records every commit, its eye, its display instant (`wp_presentation`) and every USB packet. |
| `tools/swapscope.c` | Analyzes those traces in five verdicts: commit timeline, USB timeline, a model of the documented firmware against the commits, the display timeline with on-screen time per eye and that model against the measured display instants, and an event list that attributes every hitch and every timing-block write. |
| `tools/dplltest.c` | Drives the shipped display PLL with synthetic display timelines (steady, noisy, missed vblank, late flip, discarded commit, mode change, CPU-paced scatter, 30,000 frames of game load with late flips) and reads its step-event log; 35 checks. |
| `tools/pacerprobe.c` | Without a window, drives the real emitter through `libnv3d_mc.so` with periodic reacquisitions and decides whether the sync stream continues after every timing-block write and whether the full timing block is always the last register write (the firmware corrects its stored `X` on every register write); reports the sync packet rate. |
| `tools/fx2dis.c` | 8051 disassembler for the FX2 load-record format, for your own copy of `nvstusb.fw`: descent from the reset, interrupt and autovector entries, with self-checks. The statements about the firmware in this file come from reading its output; neither the firmware nor a listing is distributed. |
| `tools/vblankscope.c` | Lists each output's mode and VRR properties from the kernel; samples the CRTC scanout sequence where the driver exposes it (`nvidia-drm` does not). |

```bash
gcc -O2 -Wall -Wextra -Werror -rdynamic tools/swapprobe.c -o build/tools/swapprobe \
    $(pkg-config --cflags --libs sdl3 libusb-1.0 wayland-client) -lEGL -lGL -ldl -lm
tcc -Wall -Werror -o build/tools/swapscope tools/swapscope.c -lm
tcc -Wall -Werror -o build/tools/dplltest tools/dplltest.c -lm -ldl
build/tools/dplltest build/classes/assets/nv3dvision/native/libnv3d_mc.so
build/tools/swapprobe build/classes/assets/nv3dvision/native/libnv3d_mc.so 20 90 /path/prefix 119.88 5600 1200 30 0
build/tools/swapscope /path/prefix 2.0
```

`swapprobe` opens a fullscreen window on the largest display and drives the emitter for the given number of seconds.

Two environment switches exist for diagnosis: `NV3D_NO_FEEDBACK=1` makes the driver ignore `wp_presentation` and use the swap-time path of earlier versions (to bisect a display problem against the feedback code), and `NV3D_NO_USB=1` gives a software-only context that never touches the emitter. Every step of the display timeline is logged to stderr as `[nv3d_mc] display step: ...` with its size, at most four lines per second.

## Controls & Commands

### Hotkeys
| Key | Action |
|---|---|
| `F6` | Cycle optical mode (`Col-Shut1px` / `Col-Shut2px` / `Full-Shut` / `Full-SBS` / `Row-Shut1px` / `Row-Shut2px` / `Check-1px` / `Check-2px`) |
| `F7` | Swap eyes (`R/L` <-> `L/R`) and reacquire emitter lock |
| `F8` | Toggle 3D Vision ON/OFF |
| `F9` | Toggle native-resolution `L / R` optical calibration card |
| `F10` | Cycle shutter cadence (`Alt` / `Hold-2` / `BFI` / `Auto`) |
| `;` / `'` | Decrease / increase shutter phase (`250 us` step) |
| `[` / `]` | Decrease / increase shutter width (`100 us` step) |
| `,` / `.` | Decrease / increase linear-RGB crosstalk cancel (`1%` step) |

### Client Commands (`/stereo3d`)
- `/stereo3d status` : live telemetry, including the measured display rate, display jitter, commit-to-display latency, timeline steps and discarded commits
- `/stereo3d vrr <auto | off | 30..180 | force 30..180>` : `auto` and `off` select display-locked presentation; a rate selects CPU-paced commits
- `/stereo3d eye-hz <30..90>` : CPU-paced per-eye switching rate (`60-180 Hz` Alt)
- `/stereo3d poll <auto | 30..180>` : emitter polling harmonic to the display, or an explicit rate
- `/stereo3d swap` : swap eye polarity (`R/L` <-> `L/R`)
- `/stereo3d mode <col1px | col2px | full | sbs | row1px | row2px | check1px | check2px>` : output mode
- `/stereo3d render <dual | dibr-z | dibr-dav2>` : stereo render pipeline
- `/stereo3d xtalk <0..18>` : linear-RGB crosstalk cancellation percentage
- `/stereo3d sep <0.5..6.5>` : infinity eye separation (% of screen width)
- `/stereo3d ipd <0.01..0.60>` / `/stereo3d conv <0.75..64>` : camera IPD and convergence plane
- `/stereo3d fps <10..120>` : stereo game FPS (default `24.00`)
- `/stereo3d phase <0..35000>` / `/stereo3d shutter <250..16000>` : IR timing in microseconds
- `/stereo3d preset <g70nc90 | g70nc120 | g70nc144>` : Odyssey G70NC presets
- `/stereo3d cal` / `hud` / `crosshair` / `hand` / `reconnect` / `on` / `off` / `toggle`

## License

MIT. See [LICENSE](LICENSE).
