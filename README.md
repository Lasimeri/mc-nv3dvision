# mc-nv3dvision

Decoupled **30.00 FPS** stereoscopic 3D Fabric client mod for **Minecraft 26.3** (Java 25, RenderPearl OpenGL 3.3 Core on Linux EGL/Wayland) with a native pure-C VRR-wired `Col-Shut1px` presenter and **NVIDIA 3D Vision 2** USB IR pyramid driver (`P854`, `0955:7003 -> 0955:0007`, `P1431` active shutter glasses).

Compatible with **Sodium** (`EGL_KHR_create_context_no_error` / `GL_CONTEXT_FLAGS=0x9` shared-context matching) and **Iris** (per-eye `Camera` position and frustum duck injection).

## Architecture

Three strictly decoupled threads isolate game rendering stalls (chunk loading, shader compilation, GC pauses) from display alternation and IR shutter synchronization:

1. **Thread 1 (Minecraft Render Thread, `30.00 FPS`, surfaceless `EGL_NO_SURFACE`):**
   - Renders Left and Right eyes from a frozen cyclopean camera pose using reversed-Z-invariant asymmetric off-axis frustum shear (`m20`).
   - Implements NVIDIA 3D Vision Developer Guide geometry rules (`GDC 2011` `<= 6.5%` Real Eye Separation cap, `NVISION08` eye-space affine first-person hand stereo for both vanilla and Iris `HandRenderer`, `BPG-05394` EMA-smoothed Laser-Sight 3D crosshair).
   - Isolates Iris temporal/depth-reprojection state (`CameraPositionTracker`, `MatrixUniforms$Previous`) per stereo eye so shaderpacks (e.g. Complementary Reimagined) never cross-contaminate `previousCameraPosition`, `gbufferPreviousProjection`, or `gbufferPreviousModelView` across eyes.
   - Captures both color (`texL`, `texR`) AND hardware depth (`depthL`, `depthR` from `mainRenderTarget.getDepthTexture()`) into a triple-buffered RenderPearl GL texture ring and publishes all four atomically under one non-blocking `GLsync` fence.
2. **Thread 2 (Native C `nv3d_present_thread`, `SCHED_RR` prio 15, owns Minecraft's `EGLSurface`):**
   - Locks exact **`120.00 Hz`** (`60.00 Hz/eye`) via hardware-native `eglSwapInterval(1)` on `120 Hz` panels (zero VRR-probe jitter or beat drops), or VRR-paces to `120.00 Hz` on `> 120 Hz` displays.
   - Renders `Col-Shut1px`, `Col-Shut2px`, or `Full-Shut` with per-eye synced hardware depth binding (`u_depth_self`, `u_depth_other`), optional live per-eye depth-buffer inspection (`/stereo3d depth`), optional depth-modulated crosstalk cancellation (`xtalk = 0%` default), and a native-resolution `L / R` optical calibration card.
3. **Thread 3 (Native C `nv3d_pacer`, `SCHED_RR` prio 20, `libusb-1.0`):**
   - Drives the Cypress FX2LP (`0955:0007`) USB IR emitter at exact crystal-trimmed **`120.00 Hz`** (`60.00 Hz/eye`) with decimated **`30-60 Hz` USB `0xAA` sync polling (`poll_div >= 2`)**:
     - Disassembled FX2LP 266.21 `0x04E1..0x0570` gates Timer-2 `RCAP2L/H` period adaptation strictly to `|interval - Z| < |Z|/32` (`3.125%`), so `poll_div >= 2` (`60 Hz` @ `poll_div=2`, `40 Hz` @ `poll_div=3`, `30 Hz` @ `poll_div=4`) leaves `RCAP2L/H` untouched at exact crystal-trimmed `Z`.
     - `0x03A8..0x03AE` autonomously flips eye bit `0xB2` and fires Timer-0 IR tokens on every `120.00 Hz` boundary while `0x0591..0x0676` applies the `+/- 5.33 us` phase-lock nudge and resets the `40`-period (`333 ms`) watchdog (`0x54..0x55`) on every `0xAA` packet.
   - Polls the physical IR pyramid front button and rear depth wheel at `10 Hz`.

## Default Configuration (`v5.0.0+mc26.3`, `schemaVersion = 8`)

- **Eye polarity:** Swapped (`swapEyes = true`, `R/L`) by default.
- **Game frame rate:** `30.00 FPS` stereo pairs (`targetGameFps = 30.0`), decoupled from `120.00 Hz` shutter switching.
- **Per-eye switching frequency:** Exact **`60.00 Hz/eye`** (`120.00 Hz` alternating `SEQ_ALT`, configurable across `30-90 Hz/eye` via `/stereo3d eye-hz <30..90>`).
- **USB `0xAA` sync polling frequency:** Default **`60.00 Hz`** (`pollSyncHz = 60.0`, `poll_div = 2` on `120.00 Hz` crystal-trimmed `Z`; configurable across **`30-60 Hz`** via `/stereo3d poll <30..60>` or `1:1` via `/stereo3d poll full`).
- **Per-eye depth sync:** `depthSync = true` (atomic `(texL, texR, depthL, depthR)` triple-buffered capture + Iris per-eye `CameraPositionTracker`, `MatrixUniforms$Previous`, and `HandRenderer` isolation).
- **Optical mode:** `Col-Shut1px` (`colMode = 0`), `xtalk = 0%` (zero black-level pedestal washout), `phaseUs = 5000`, `shutterUs = 1200`.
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
cp dist/nv3dvision-5.0.0+mc26.3.jar ~/.minecraft/mods/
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
- `/stereo3d eye-hz <30..90>` : Set per-eye switching rate directly (`60` default = exact `120.00 Hz` Alt)
- `/stereo3d poll <auto | full | 30..120>` : Set decimated USB `0xAA` sync polling (`60` default = `poll_div=2`, `30` = `poll_div=4`, `full` = `1:1`)
- `/stereo3d depth` / `/stereo3d depth-sync` : Toggle live per-eye hardware depth visualizer or per-eye depth buffer capture & Iris temporal isolation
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
