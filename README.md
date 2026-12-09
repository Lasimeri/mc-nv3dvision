# mc-nv3dvision

Decoupled **30.00 FPS** stereoscopic 3D Fabric client mod for **Minecraft 26.3** (Java 25, RenderPearl OpenGL 3.3 Core on Linux EGL/Wayland) with a native pure-C VRR-wired `Col-Shut1px` presenter and **NVIDIA 3D Vision 2** USB IR pyramid driver (`P854`, `0955:7003 -> 0955:0007`, `P1431` active shutter glasses).

Compatible with **Sodium** (`EGL_KHR_create_context_no_error` / `GL_CONTEXT_FLAGS=0x9` shared-context matching) and **Iris** (per-eye `Camera` position and frustum duck injection).

## Architecture

Three strictly decoupled threads isolate game rendering stalls (chunk loading, shader compilation, GC pauses) from display alternation and IR shutter synchronization:

1. **Thread 1 (Minecraft Render Thread, `30.00 FPS`, surfaceless `EGL_NO_SURFACE`):**
   - Renders Left and Right eyes from a frozen cyclopean camera pose using reversed-Z-invariant asymmetric off-axis frustum shear (`m20`).
   - Implements NVIDIA 3D Vision Developer Guide geometry rules (`GDC 2011` `<= 6.5%` Real Eye Separation cap, `NVISION08` eye-space affine first-person hand stereo, `BPG-05394` EMA-smoothed Laser-Sight 3D crosshair).
   - Publishes `(texL, texR)` into a triple-buffered RenderPearl GL texture ring with a non-blocking `GLsync` fence.
2. **Thread 2 (Native C `nv3d_present_thread`, `SCHED_RR` prio 15, owns Minecraft's `EGLSurface`):**
   - Drives VRR-paced display scanout via `glFinish()` + `clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME)` + x86 `pause` spin before `eglSwapBuffers()`.
   - Automatically probes VRR lock vs windowed compositor quantization (re-probing on `F11` fullscreen toggle or resize).
   - Renders `Col-Shut1px`, `Col-Shut2px`, or `Full-Shut` with optional linear-RGB crosstalk cancellation (`cancel_xtalk`) and a native-resolution column-masked `L / R` optical calibration card.
3. **Thread 3 (Native C `nv3d_pacer`, `SCHED_RR` prio 20, `libusb-1.0`):**
   - Drives the Cypress FX2LP (`0955:0007`) USB IR emitter using a critically damped Type-II PLL (`alpha=0.03`, `beta=0.00022`), a Dynamic VRR Frequency Follower (`28.5-240 Hz`), a 4-frame VRR phase-step filter, FX2LP Timer-2 `Z` crystal auto-trim, and the 266.21 `cmd_tim`-last `0x140D` register invariant.
   - Polls the physical IR pyramid front button and rear depth wheel at `10 Hz`.

## Default Configuration (`v4.5.0+mc26.3`, `schemaVersion = 7`)

- **Eye polarity:** Swapped (`swapEyes = true`, `R/L`) by default.
- **Game frame rate:** `30.00 FPS` stereo pairs (`targetGameFps = 30.0`), decoupled from shutter switching.
- **Per-eye switching frequency (`30-90 Hz` band):** Default **`45.00 Hz/eye`** (`90.00 Hz` VRR `Alt`, configurable across the full `30-90 Hz/eye` range via `/stereo3d eye-hz <30..90>` -> `60-180 Hz` alternating VRR).
- **Sync polling frequency (`30-60 Hz` band):** Default **`45.00 Hz`** full L+R stereo-pair sync (harmonically locked to `90.00 Hz` alternating half-cycles to stay above the `P1431` `85 Hz` hardware lock floor); raw USB emitter polling is also unlocked across `30-180 Hz` via `/stereo3d poll <30..180>` (including explicit `30-60 Hz` override).
- **Optical mode:** `Col-Shut1px` (`colMode = 0`), `xtalk = 0%` (zero black-level pedestal washout), `phaseUs90 = 14250`, `shutterUs90 = 2800`.
- **Stereo camera:** `ipdBlocks = 0.16`, `convergenceBlocks = 2.0`, `handStereo = true`, `crosshair3d = true`.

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
- `gcc`, `libusb-1.0` headers/libs, EGL/OpenGL headers/libs
- Minecraft `26.3` with Fabric Loader `>= 0.20.1` and Fabric API installed in `$MC_DIR` (`$HOME/.minecraft` by default)

```bash
./build.sh
cp dist/nv3dvision-4.5.0+mc26.3.jar ~/.minecraft/mods/
```

Environment overrides supported by `build.sh`: `JDK`, `MC_DIR`, `MC_JAR`, `FAPI_JAR`, `NVST_FW`.

## Controls & Commands

### Hotkeys
| Key | Action |
|---|---|
| `F6` | Cycle optical mode (`Col-Shut1px` / `Col-Shut2px` / `Full-Shut`) |
| `F7` | Swap eyes (`R/L` <-> `L/R`) and reacquire emitter lock |
| `F8` | Toggle 3D Vision ON/OFF |
| `F9` | Toggle native-resolution `L / R` optical calibration card |
| `F10` | Cycle shutter cadence (`Alt` / `Hold-2` / `BFI` / `Auto`) |
| `;` / `'` | Decrease / increase shutter phase (`250 us` step) |
| `[` / `]` | Decrease / increase shutter width (`100 us` step) |
| `,` / `.` | Decrease / increase linear-RGB crosstalk cancel (`1%` step) |

### Client Commands (`/stereo3d`)
- `/stereo3d status` : Full live telemetry (game FPS, presenter Hz, PLL, IR Hz & Hz/eye, USB latency/jitter, separation, eye order)
- `/stereo3d eye-hz <30..90>` : Set per-eye switching rate directly (`30-90 Hz/eye` -> `60-180 Hz` Alt VRR)
- `/stereo3d poll <auto | 30..180>` : Set emitter polling to VRR-harmonic auto or explicit rate (`30-60 Hz` unlocked)
- `/stereo3d vrr <auto | off | 30..180 | force 30..180>` : Configure VRR presenter target rate
- `/stereo3d swap` : Swap eye polarity (`R/L` <-> `L/R`)
- `/stereo3d mode <col1px | col2px | full>` : Select column-shutter or full-frame mode
- `/stereo3d xtalk <0..18>` : Set linear-RGB crosstalk cancellation percentage
- `/stereo3d sep <0.5..6.5>` : Set infinity eye separation (% of screen width)
- `/stereo3d ipd <0.01..0.60>` / `/stereo3d conv <0.75..64>` : Tune camera IPD and convergence plane
- `/stereo3d fps <10..120>` : Set decoupled stereo game FPS (default `30.00`)
- `/stereo3d phase <0..35000>` / `/stereo3d shutter <250..16000>` : Tune IR timing registers in microseconds
- `/stereo3d preset <g70nc90 | g70nc120 | g70nc144>` : Apply Odyssey G70NC display presets
- `/stereo3d cal` / `hud` / `crosshair` / `hand` / `reconnect` / `on` / `off` / `toggle`

## License

MIT. See [LICENSE](LICENSE).
