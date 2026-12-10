package io.github.lasimeri.nv3dvision;

import com.google.gson.Gson;
import com.google.gson.GsonBuilder;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;

/**
 * Persistent configuration for NVIDIA 3D Vision 2 (P854 + P1431) in Minecraft 26.3 (v4.7.1).
 * Since v4.7.0 the display is the master clock: vrrSyncHz = 0 presents one frame per compositor
 * cycle at the panel's own rate and phase is counted from the measured display instant of the
 * eye's frame. A vrrSyncHz of 30..180 paces commits on the CPU clock instead; the compositor then
 * decides when each one is displayed (measured on KWin 6.8.3: 0.7 to 8.0 ms later, varying).
 * The default target is the 144 Hz mode: 72 Hz per eye, a sync packet every 3rd refresh (48 Hz)
 * and 24 FPS gameplay, one game frame per 3 stereo pairs (schemaVersion 17).
 * The remaining lines describe the settings as first introduced:
 * Combines:
 *   - Default swapped eye polarity (swapEyes=true, R/L), 90.00 Hz VRR Alt Col-Shut1px
 *     (45.00 Hz/eye switching inside 30-90 Hz, 45.00 Hz full L+R stereo pair sync inside 30-60 Hz,
 *     ph=14250, sh=2800, xt=0% zero pedestal washout) + automatic 120.00 Hz VSync fallback when windowed
 *   - Unlocked 30-60 Hz raw polling sync (/stereo3d poll 30..180) and 30-90 Hz per-eye switching (/stereo3d eye-hz 30..90)
 *   - Official NVIDIA 3D Vision Game Developer Guide (GDC 2011 / BPG-05394-001_v04 / WP-05482-001_v01)
 *     Real Eye Separation budget: ipdBlocks=0.16, convergenceBlocks=2.0 (~3.2% screen parallax @ inf,
 *     < 50% of 6.5 cm real eye separation on 43" panel, scene range [Conv/2=1.0, 100*Conv=200] blocks)
 *   - NVISION08 first-person hand stereo depth + smooth BPG-05394 Laser-Sight 3D crosshair
 */
public final class StereoConfig {
    private static final Logger LOG = LoggerFactory.getLogger("nv3dvision");
    private static final Gson GSON = new GsonBuilder().setPrettyPrinting().create();

    public int schemaVersion = 17;
    public boolean enabled = true;
    public double targetGameFps = 24.0;              /* 143.99 Hz mode: 72 Hz/eye pairs / 24 FPS = exact 3:1 (6 refreshes per game frame) */
    public int seqMode = NativeEmitter.SEQ_ALT;
    public double emitOverrideHz = 0.0;              /* 0 = VRR-PLL crystal-immune sync (48.00 Hz USB on 96.00 Hz IR) */
    public double vrrSyncHz = 0.0;                   /* 0 = display-locked (one frame per compositor cycle); 30..180 = CPU-paced */
    public boolean vrrForce = false;                 /* true = skip windowed quantization fallback */
    public int colMode = NativeEmitter.COL_SHUT_1PX; /* 0=Col-Shut1px, 1=Col-Shut2px, 2=Full-Shut, 3=Full-SBS */
    public int renderMode = NativeEmitter.RENDER_DUAL; /* 0=Dual-Pass, 1=Single-Pass DIBR (GPU Z), 2=DIBR (Depth Anything V2) */
    public float depthStab = 0.72f;                  /* Temporal depth stabilization strength [0.0..0.95] */
    public boolean sbsExact1080 = true;              /* true = exact 3840x1080 1:1 letterbox in Full-SBS */

    /* Dual optically calibrated G70NC profiles (100.00 Hz VRR default, zero xtalk pedestal lift) */
    public double phaseUs90 = 14250.0;               /* 90-100 Hz VRR lock */
    public double shutterUs90 = 2000.0;              /* Clean settled VA window @ 100 Hz */
    public float xtalk90 = 0.00f;

    public double phaseUs = 5600.0;                  /* Window start after the display instant of the eye's frame */
    public double shutterUs = 1200.0;                /* Clean settled VA window @ 120 Hz (zero flash) */
    public float xtalk = 0.00f;                      /* Zero gray/white pedestal lift */

    /* NVIDIA 3D Vision Developer Guide camera & depth comfort settings */
    public float ipdBlocks = 0.16f;                  /* ~3.2% screen-width infinity parallax @ FOV 70 */
    public float convergenceBlocks = 2.0f;           /* Zero-parallax screen plane ([1.0..200.0] budget) */
    public boolean handStereo = true;                /* NVISION08 volumetric first-person hand depth */
    public boolean swapEyes = true;                  /* Default swapped eyes (R/L) */
    public boolean crosshair3d = true;               /* BPG-05394 Laser-Sight 3D depth crosshair */
    public boolean hwControls = false;               /* Disabled by default to prevent phantom IPD/off drift */
    public boolean hudOverlay = true;
    public boolean calCard = false;

    public double activePhaseUs(boolean vrr90)   { return vrr90 ? phaseUs90 : phaseUs; }
    public double activeShutterUs(boolean vrr90) { return vrr90 ? shutterUs90 : shutterUs; }
    public float  activeXtalk(boolean vrr90)     { return vrr90 ? xtalk90 : xtalk; }

    public void setActivePhaseUs(boolean vrr90, double v) {
        if (vrr90) phaseUs90 = v; else phaseUs = v;
    }

    public void setActiveShutterUs(boolean vrr90, double v) {
        if (vrr90) shutterUs90 = v; else shutterUs = v;
    }

    public void setActiveXtalk(boolean vrr90, float v) {
        if (vrr90) xtalk90 = v; else xtalk = v;
    }

    public void clamp() {
        if (targetGameFps < 10.0 || targetGameFps > 120.0 || !Double.isFinite(targetGameFps)) {
            targetGameFps = 24.0;
        }
        if (seqMode < NativeEmitter.SEQ_HOLD2 || seqMode > NativeEmitter.SEQ_AUTO) {
            seqMode = NativeEmitter.SEQ_AUTO;
        }
        if (colMode < NativeEmitter.COL_SHUT_1PX || colMode > NativeEmitter.COL_FULL_SBS) {
            colMode = NativeEmitter.COL_SHUT_1PX;
        }
        if (renderMode < NativeEmitter.RENDER_DUAL || renderMode > NativeEmitter.RENDER_DIBR_DAV2) {
            renderMode = NativeEmitter.RENDER_DUAL;
        }
        if (!Float.isFinite(depthStab)) depthStab = 0.72f;
        if (depthStab < 0.0f) depthStab = 0.0f;
        if (depthStab > 0.95f) depthStab = 0.95f;
        if (!Double.isFinite(vrrSyncHz) || vrrSyncHz <= 0.0) {
            vrrSyncHz = 0.0;
        } else {
            if (vrrSyncHz < 30.0) vrrSyncHz = 30.0;
            if (vrrSyncHz > 180.0) vrrSyncHz = 180.0;
        }
        if (!Float.isFinite(xtalk)) xtalk = 0.00f;
        if (xtalk < 0.0f) xtalk = 0.0f;
        if (xtalk > 0.18f) xtalk = 0.18f;
        if (!Float.isFinite(xtalk90)) xtalk90 = 0.00f;
        if (xtalk90 < 0.0f) xtalk90 = 0.0f;
        if (xtalk90 > 0.18f) xtalk90 = 0.18f;
        if (!Double.isFinite(emitOverrideHz) || emitOverrideHz <= 0.0) {
            emitOverrideHz = 0.0;
        } else {
            if (emitOverrideHz < 30.0) emitOverrideHz = 30.0;
            if (emitOverrideHz > 180.0) emitOverrideHz = 180.0;
        }
        if (!Double.isFinite(phaseUs)) phaseUs = 5600.0;
        if (phaseUs < 0.0) phaseUs = 0.0;
        if (phaseUs > 35000.0) phaseUs = 35000.0;
        if (!Double.isFinite(shutterUs)) shutterUs = 1200.0;
        if (shutterUs < 250.0) shutterUs = 250.0;
        if (shutterUs > 16000.0) shutterUs = 16000.0;
        if (!Double.isFinite(phaseUs90)) phaseUs90 = 14250.0;
        if (phaseUs90 < 0.0) phaseUs90 = 0.0;
        if (phaseUs90 > 35000.0) phaseUs90 = 35000.0;
        if (!Double.isFinite(shutterUs90)) shutterUs90 = 2000.0;
        if (shutterUs90 < 250.0) shutterUs90 = 250.0;
        if (shutterUs90 > 16000.0) shutterUs90 = 16000.0;
        if (!Float.isFinite(ipdBlocks)) ipdBlocks = 0.16f;
        if (ipdBlocks < 0.01f) ipdBlocks = 0.01f;
        if (ipdBlocks > 0.60f) ipdBlocks = 0.60f;
        if (!Float.isFinite(convergenceBlocks)) convergenceBlocks = 2.0f;
        if (convergenceBlocks < 0.75f) convergenceBlocks = 0.75f;
        if (convergenceBlocks > 64.0f) convergenceBlocks = 64.0f;
    }

    public String seqName() {
        return switch (seqMode) {
            case NativeEmitter.SEQ_HOLD2 -> "Hold-2";
            case NativeEmitter.SEQ_BFI   -> "BFI";
            case NativeEmitter.SEQ_ALT   -> "Alt";
            default                      -> "Auto";
        };
    }

    public String colModeName() {
        return switch (colMode) {
            case NativeEmitter.COL_SHUT_2PX  -> "Col-Shut2px";
            case NativeEmitter.COL_FULL_SHUT -> "Full-Shut";
            case NativeEmitter.COL_FULL_SBS  -> sbsExact1080 ? "Full-SBS-3840x1080" : "Full-SBS";
            default                          -> "Col-Shut1px";
        };
    }

    public String renderModeName() {
        return switch (renderMode) {
            case NativeEmitter.RENDER_DIBR_Z    -> "DIBR-Z";
            case NativeEmitter.RENDER_DIBR_DAV2 -> "DIBR-DAv2";
            default                             -> "Dual";
        };
    }

    public static StereoConfig load(Path configDir) {
        Path file = configDir.resolve("nv3dvision.json");
        if (Files.isRegularFile(file)) {
            try {
                String raw = Files.readString(file);
                StereoConfig cfg = GSON.fromJson(raw, StereoConfig.class);
                if (cfg != null) {
                    boolean migrated = false;
                    if (cfg.schemaVersion < 2) {
                        cfg.phaseUs = 5000.0;
                        cfg.shutterUs = 1200.0;
                        cfg.crosshair3d = true;
                        cfg.hwControls = true;
                        migrated = true;
                    }
                    if (cfg.schemaVersion < 3) {
                        cfg.colMode = NativeEmitter.COL_SHUT_1PX;
                        cfg.xtalk = 0.04f;
                        migrated = true;
                    }
                    if (cfg.schemaVersion < 4) {
                        cfg.phaseUs90 = 14250.0;
                        cfg.shutterUs90 = 2000.0;
                        cfg.xtalk90 = 0.00f;
                        cfg.ipdBlocks = 0.16f;
                        cfg.convergenceBlocks = 2.0f;
                        cfg.handStereo = true;
                        migrated = true;
                    }
                    if (cfg.schemaVersion < 5) {
                        cfg.colMode = NativeEmitter.COL_SHUT_1PX;
                        migrated = true;
                    }
                    if (cfg.schemaVersion < 15) {
                        boolean keepSwap = (cfg.schemaVersion >= 12);
                        boolean keepRender = (cfg.schemaVersion >= 14);
                        cfg.enabled = true;
                        cfg.targetGameFps = 24.0;
                        cfg.seqMode = NativeEmitter.SEQ_ALT;
                        cfg.vrrSyncHz = 96.0;
                        cfg.vrrForce = false;
                        cfg.emitOverrideHz = 0.0;
                        cfg.phaseUs = 5000.0;
                        cfg.shutterUs = 1200.0;
                        cfg.xtalk = 0.00f;
                        cfg.phaseUs90 = 14250.0;
                        cfg.shutterUs90 = 2000.0;
                        cfg.xtalk90 = 0.00f;
                        if (!keepRender) {
                            cfg.colMode = NativeEmitter.COL_SHUT_1PX;
                            cfg.renderMode = NativeEmitter.RENDER_DUAL;
                            cfg.depthStab = 0.72f;
                            cfg.sbsExact1080 = true;
                        }
                        cfg.ipdBlocks = 0.16f;
                        cfg.convergenceBlocks = 2.0f;
                        if (!keepSwap) cfg.swapEyes = true;
                        cfg.hwControls = false;
                        cfg.schemaVersion = 15;
                        migrated = true;
                    }
                    if (cfg.schemaVersion < 16) {
                        /* v4.7.0: display-locked presentation. The CPU pacer goes off, the game rate
                         * becomes 30 FPS, and the phase moves to its new reference: measured on this
                         * pipeline, the swap-time reference of earlier versions ran 16,053 us ahead of
                         * the display instant, which is two periods minus 621 us, so the same optical
                         * window is the old value plus about 600 us (arithmetic, to be tuned by eye). */
                        cfg.vrrSyncHz = 0.0;
                        cfg.vrrForce = false;
                        cfg.targetGameFps = 30.0;
                        cfg.phaseUs += 600.0;
                        cfg.schemaVersion = 16;
                        migrated = true;
                    }
                    if (cfg.schemaVersion < 17) {
                        /* One frame per compositor cycle on a 143.99 Hz mode gives 72 Hz per eye,
                         * and 24 FPS is an exact 3:1 of it. That cadence exists only display-locked: a
                         * CPU-paced rate (96 Hz was the schema 15 default) beats 2:3 against a 144 Hz
                         * panel, so the pacer goes off. Every other field stays as the user has it. */
                        cfg.targetGameFps = 24.0;
                        cfg.vrrSyncHz = 0.0;
                        cfg.schemaVersion = 17;
                        migrated = true;
                    }
                    cfg.clamp();
                    if (migrated) cfg.save(configDir);
                    return cfg;
                }
            } catch (Exception e) {
                LOG.warn("[nv3dvision] Failed to read {}: {}", file, e.toString());
            }
        }
        StereoConfig cfg = new StereoConfig();
        cfg.save(configDir);
        return cfg;
    }

    public void save(Path configDir) {
        clamp();
        Path file = configDir.resolve("nv3dvision.json");
        try {
            Files.createDirectories(configDir);
            Files.writeString(file, GSON.toJson(this) + "\n");
        } catch (IOException e) {
            LOG.warn("[nv3dvision] Failed to save {}: {}", file, e.toString());
        }
    }
}
