package io.github.lasimeri.nv3dvision;

import com.mojang.blaze3d.pipeline.RenderTarget;
import com.mojang.blaze3d.platform.Monitor;
import com.mojang.blaze3d.platform.VideoMode;
import com.mojang.blaze3d.systems.RenderSystem;
import com.mojang.blaze3d.vertex.PoseStack;
import com.mojang.renderpearl.api.GpuFormat;
import com.mojang.renderpearl.api.commands.CommandEncoder;
import com.mojang.renderpearl.api.device.GpuDevice;
import com.mojang.renderpearl.api.textures.GpuTexture;
import com.mojang.renderpearl.backend.opengl.GlTexture;
import java.nio.file.Path;
import java.util.concurrent.locks.LockSupport;
import net.minecraft.client.Camera;
import net.minecraft.client.Minecraft;
import net.minecraft.client.renderer.culling.Frustum;
import net.minecraft.client.renderer.state.level.CameraRenderState;
import net.minecraft.core.BlockPos;
import net.minecraft.world.phys.HitResult;
import net.minecraft.world.phys.Vec3;
import org.joml.Matrix4f;
import org.joml.Quaternionf;
import org.joml.Vector3f;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;

/**
 * True 3-Thread Decoupled VRR-Wired Stereo Engine (v4.1.0) for Minecraft 26.3:
 *
 *   Thread 1 (Minecraft Render thread, 30.00 FPS, surfaceless EGL_NO_SURFACE):
 *     Renders Left & Right eyes with NVIDIA 3D Vision Developer Guide camera math:
 *       - Frozen cyclopean pose + reversed-Z-invariant asymmetric off-axis frustum shear (m20)
 *       - Real Eye Separation divergence safety clamp (<= 6.5% screen width at infinity, GDC 2011)
 *       - NVISION08 volumetric first-person hand stereo frustum with zero screen-edge violation
 *       - BPG-05394 temporally smoothed Laser-Sight 3D crosshair with Conv/2 comfort floor
 *     Publishes (glIdL, glIdR) via triple-buffered RenderPearl GL texture ring + GLsync fence.
 *
 *   Thread 2 (Native C nv3d_present_thread, VRR-wired 90.00 Hz / 120.00 Hz):
 *     Owns Minecraft's Wayland EGLSurface exclusively. Drives VRR scanout via glFinish() +
 *     CLOCK_MONOTONIC TIMER_ABSTIME + x86 pause spin before eglSwapBuffers(), auto-detects
 *     windowed compositor quantization vs fullscreen/Always VRR lock, and renders Col-Shut1px.
 *
 *   Thread 3 (Native C nv3d_pacer, 0955:0007 FX2LP USB IR):
 *     Type-II PLL + Dynamic VRR Frequency Follower + FX2LP Timer-2 Z crystal auto-trim.
 */
public final class StereoEngine {
    private static final Logger LOG = LoggerFactory.getLogger("nv3dvision");
    private static final int TEX_USAGE = GpuTexture.USAGE_COPY_DST
            | GpuTexture.USAGE_COPY_SRC
            | GpuTexture.USAGE_TEXTURE_BINDING
            | GpuTexture.USAGE_RENDER_ATTACHMENT;
    private static final int RING_SLOTS = 3;

    /* NVIDIA GDC 2011 Real Eye Separation hard cap: max 6.5% screen width at infinity (zero divergence) */
    private static final float MAX_INF_PARALLAX_FRAC = 0.065f;
    /* NVISION08 first-person hand convergence plane (wrist at screen edge -> zero window violation) */
    private static final float HAND_IPD_SCALE = 0.25f;
    private static final float HAND_CONV_BLOCKS = 0.55f;

    public static final int SLOT_PASSTHROUGH      = 0;
    public static final int SLOT_RENDER_LEFT      = 2;
    public static final int SLOT_RENDER_RIGHT     = 3;
    public static final int SLOT_RENDER_MONO_MENU = 4;

    private static final int PHASE_IDLE         = 0;
    private static final int PHASE_RENDER_RIGHT = 1;

    private static final StereoEngine INSTANCE = new StereoEngine();

    private Path configDir;
    private StereoConfig cfg = new StereoConfig();
    private long nativeHandle = 0L;
    private boolean emitterCfgDirty = true;
    private boolean vrrCfgDirty = true;
    private boolean decoupledAttached = false;
    private boolean decoupleFailed = false;
    private boolean pendingDetach = false;
    private boolean lastVrr90Active = false;

    /* Display & exact 30.00 FPS game-thread pacing */
    private double detectedDispHz = 120.0;
    private long lastMonitorPollNs = 0L;
    private int currentSlotAction = SLOT_PASSTHROUGH;
    private int renderPhase = PHASE_IDLE;
    private long nextPairDeadlineNs = 0L;
    private boolean shouldPaceAfterFrame = false;

    /* Frozen cyclopean camera snapshot shared identically across Left -> Right eye */
    private boolean hasFrozenPose = false;
    private Vec3 snapPos = Vec3.ZERO;
    private float snapXRot = 0.0f;
    private float snapYRot = 0.0f;
    private float snapM00 = 0.803f;
    private float lastEffIpd = 0.16f;
    private float smoothCrosshairDist = 4.0f;
    private final Vector3f snapLeft = new Vector3f(-1.0f, 0.0f, 0.0f);
    private final Quaternionf snapOrientation = new Quaternionf();
    private final Matrix4f snapViewRot = new Matrix4f();
    private final Matrix4f snapProj = new Matrix4f();
    private final Matrix4f handStereoScratch = new Matrix4f();

    /* Triple-buffered RenderPearl GL color+depth texture ring (safe for concurrent Thread 2 read) */
    private int texW = 0;
    private int texH = 0;
    private GpuFormat texFmt = null;
    private GpuFormat depthFmt = null;
    private final GpuTexture[][] ringTex = new GpuTexture[RING_SLOTS][2];
    private final int[][] ringGlId = new int[RING_SLOTS][2];
    private final GpuTexture[][] ringDepth = new GpuTexture[RING_SLOTS][2];
    private final int[][] ringDepthGlId = new int[RING_SLOTS][2];
    private int writeSlot = 0;
    private boolean depthSyncedActive = false;

    /* Deferred texture retirement on resize so Thread 2 never touches a freed GL ID */
    private GpuTexture[][] retiredTex = null;
    private GpuTexture[][] retiredDepth = null;
    private int retireCountdown = 0;

    /* Rolling telemetry */
    private final double[] nativeStats = new double[22];
    private final int[] hwInputBuf = new int[3];
    private long lastStatsPollNs = 0L;
    private long rateWindowStartNs = 0L;
    private int pairCountWindow = 0;
    private double measuredStereoFps = 0.0;
    private boolean prevActive = false;

    private StereoEngine() {}

    public static StereoEngine get() {
        return INSTANCE;
    }

    public void init(Path cfgDir) {
        this.configDir = cfgDir;
        this.cfg = StereoConfig.load(cfgDir);
        connectEmitter();
        this.emitterCfgDirty = true;
        this.vrrCfgDirty = true;
    }

    public boolean connectEmitter() {
        boolean wasAttached = decoupledAttached;
        if (wasAttached) {
            NativeEmitter.presenterDetach(nativeHandle);
            decoupledAttached = false;
        }
        if (nativeHandle != 0L) {
            NativeEmitter.close(nativeHandle);
            nativeHandle = 0L;
        }
        nativeHandle = NativeEmitter.open(configDir);
        emitterCfgDirty = true;
        vrrCfgDirty = true;
        decoupleFailed = false;
        boolean hasHw = NativeEmitter.hasEmitter(nativeHandle);
        if (hasHw) {
            LOG.info("[nv3dvision] Connected to NVIDIA 3D Vision USB IR emitter (0955:0007)");
        } else {
            LOG.warn("[nv3dvision] NVIDIA 3D Vision USB IR emitter not found (decoupled presenter active; use /stereo3d reconnect)");
        }
        return hasHw;
    }

    public void shutdown() {
        if (nativeHandle != 0L) {
            if (decoupledAttached) {
                NativeEmitter.presenterDetach(nativeHandle);
                decoupledAttached = false;
            }
            NativeEmitter.setEnabled(nativeHandle, false);
            NativeEmitter.close(nativeHandle);
            nativeHandle = 0L;
        }
        releaseGpuResources();
    }

    public StereoConfig config()        { return cfg; }
    public boolean isActive()           { return cfg.enabled; }
    public boolean isDecoupledAttached(){ return decoupledAttached; }
    public boolean hasEmitter()         { return NativeEmitter.hasEmitter(nativeHandle); }

    /** True when VRR pacing is actively locked/probing near <= 105 Hz (selects 90 Hz G70NC calibration). */
    public boolean isVrrLowRateProfile() {
        int st = statVrrState();
        boolean vrrActive = (st == NativeEmitter.VRR_LOCKED || st == NativeEmitter.VRR_PROBING);
        return vrrActive && cfg.vrrSyncHz >= 30.0 && cfg.vrrSyncHz <= 105.0;
    }

    /** Native hardware VSync (0.0) when monitor already matches vrrSyncHz within 0.6 Hz (exact 120.00 Hz lock). */
    private double effectiveVrrPaceHz() {
        if (cfg.vrrSyncHz < 30.0) return 0.0;
        if (!cfg.vrrForce && Math.abs(cfg.vrrSyncHz - detectedDispHz) <= 0.6) return 0.0;
        return cfg.vrrSyncHz;
    }

    public boolean hasDepthSync() { return depthSyncedActive; }

    public void markConfigDirtyAndSave() {
        cfg.clamp();
        emitterCfgDirty = true;
        vrrCfgDirty = true;
        if (nativeHandle != 0L) {
            boolean vrr90 = isVrrLowRateProfile();
            NativeEmitter.presenterSetFlags(nativeHandle, cfg.swapEyes, cfg.calCard,
                    cfg.colMode, cfg.depthView, cfg.activeXtalk(vrr90));
        }
        if (configDir != null) {
            cfg.save(configDir);
        }
    }

    public void swapEyesAndReacquire() {
        cfg.swapEyes = !cfg.swapEyes;
        NativeEmitter.reacquire(nativeHandle);
        markConfigDirtyAndSave();
    }

    public void setEnabled(boolean on) {
        if (cfg.enabled != on) {
            cfg.enabled = on;
            if (!on) {
                renderPhase = PHASE_IDLE;
                hasFrozenPose = false;
                pendingDetach = true;
                if (nativeHandle != 0L) {
                    NativeEmitter.setEnabled(nativeHandle, false);
                }
            } else {
                decoupleFailed = false;
                nextPairDeadlineNs = 0L;
                emitterCfgDirty = true;
                vrrCfgDirty = true;
            }
            markConfigDirtyAndSave();
        }
    }

    public String pollHardwareControls() {
        if (!cfg.hwControls || nativeHandle == 0L) return null;
        NativeEmitter.pollInput(nativeHandle, hwInputBuf);
        int wheel = hwInputBuf[0];
        int pwheel = hwInputBuf[1];
        int btn = hwInputBuf[2];
        if (wheel == 0 && pwheel == 0 && btn == 0) return null;

        String msg = null;
        if (btn > 0) {
            setEnabled(!cfg.enabled);
            msg = "HW Button -> 3D Vision " + (cfg.enabled ? "ON" : "OFF");
        }
        if (wheel != 0) {
            cfg.ipdBlocks += wheel * 0.005f;
            markConfigDirtyAndSave();
            msg = String.format("HW Wheel -> IPD %.3f (sep %.1f%%)", cfg.ipdBlocks, effectiveInfParallaxPct());
        }
        if (pwheel != 0) {
            cfg.convergenceBlocks += pwheel * 0.20f;
            markConfigDirtyAndSave();
            msg = String.format("HW Wheel+Btn -> Convergence %.2f blocks", cfg.convergenceBlocks);
        }
        return msg;
    }

    /* ---- Game Render Thread Lifecycle (completely decoupled from VRR/120 Hz swapchain!) ---- */

    public int beginDisplayFrame(Minecraft mc, boolean renderLevel) {
        long nowNs = NativeEmitter.monoNs();

        if (pendingDetach) {
            pendingDetach = false;
            if (decoupledAttached && nativeHandle != 0L) {
                NativeEmitter.presenterDetach(nativeHandle);
                decoupledAttached = false;
            }
        }

        if (!cfg.enabled) {
            if (prevActive) {
                prevActive = false;
                if (decoupledAttached && nativeHandle != 0L) {
                    NativeEmitter.presenterDetach(nativeHandle);
                    decoupledAttached = false;
                }
                if (nativeHandle != 0L) {
                    NativeEmitter.setEnabled(nativeHandle, false);
                }
            }
            currentSlotAction = SLOT_PASSTHROUGH;
            shouldPaceAfterFrame = false;
            return SLOT_PASSTHROUGH;
        }

        if (!prevActive) {
            prevActive = true;
            emitterCfgDirty = true;
            vrrCfgDirty = true;
            nextPairDeadlineNs = nowNs;
            renderPhase = PHASE_IDLE;
            rateWindowStartNs = nowNs;
            pairCountWindow = 0;
        }

        if (nativeHandle != 0L && mc != null && mc.getWindow() != null) {
            boolean fs = mc.getWindow().isExclusiveFullscreen()
                    || (mc.options != null && Boolean.TRUE.equals(mc.options.fullscreen().get()));
            NativeEmitter.notifyFullscreen(nativeHandle, fs);
        }

        if (nowNs - lastMonitorPollNs > 2_000_000_000L) {
            lastMonitorPollNs = nowNs;
            double hz = queryMonitorHz(mc);
            if (hz >= 30.0 && hz <= 240.0 && Math.abs(hz - detectedDispHz) > 0.25) {
                detectedDispHz = hz;
                emitterCfgDirty = true;
                LOG.info("[nv3dvision] Detected monitor refresh: {} Hz", String.format("%.2f", hz));
            }
        }

        if (nowNs - lastStatsPollNs >= 100_000_000L && nativeHandle != 0L) {
            lastStatsPollNs = nowNs;
            NativeEmitter.stats(nativeHandle, nativeStats);
            boolean vrr90Now = isVrrLowRateProfile();
            if (vrr90Now != lastVrr90Active) {
                lastVrr90Active = vrr90Now;
                emitterCfgDirty = true;
            }
        }

        if (vrrCfgDirty && nativeHandle != 0L) {
            vrrCfgDirty = false;
            NativeEmitter.setVrr(nativeHandle, effectiveVrrPaceHz(), cfg.vrrForce);
        }

        if (emitterCfgDirty && nativeHandle != 0L) {
            emitterCfgDirty = false;
            boolean vrr90 = isVrrLowRateProfile();
            double paceHz = effectiveVrrPaceHz();
            double targetDispHz = (statVrrState() == NativeEmitter.VRR_LOCKED
                    || statVrrState() == NativeEmitter.VRR_PROBING) && paceHz >= 30.0
                    ? paceHz : detectedDispHz;
            double maxSh = NativeEmitter.maxShutterUs(targetDispHz, cfg.seqMode, cfg.emitOverrideHz);
            double effSh = Math.min(cfg.activeShutterUs(vrr90), maxSh);
            NativeEmitter.configure(nativeHandle, targetDispHz, cfg.seqMode,
                    cfg.emitOverrideHz, cfg.pollSyncHz, cfg.activePhaseUs(vrr90), effSh);
            NativeEmitter.setHwPoll(nativeHandle, cfg.hwControls);
            NativeEmitter.presenterSetFlags(nativeHandle, cfg.swapEyes, cfg.calCard,
                    cfg.colMode, cfg.depthView, cfg.activeXtalk(vrr90));
        }

        boolean inWorld = renderLevel && mc.isGameLoadFinished() && mc.level != null;

        if (renderPhase == PHASE_RENDER_RIGHT) {
            renderPhase = PHASE_IDLE;
            if (inWorld && hasFrozenPose) {
                currentSlotAction = SLOT_RENDER_RIGHT;
                shouldPaceAfterFrame = true;
            } else {
                hasFrozenPose = false;
                currentSlotAction = SLOT_RENDER_MONO_MENU;
                shouldPaceAfterFrame = true;
            }
            return currentSlotAction;
        }

        if (inWorld) {
            currentSlotAction = SLOT_RENDER_LEFT;
            renderPhase = PHASE_RENDER_RIGHT;
            shouldPaceAfterFrame = false;
        } else {
            hasFrozenPose = false;
            currentSlotAction = SLOT_RENDER_MONO_MENU;
            shouldPaceAfterFrame = true;
        }
        return currentSlotAction;
    }

    public int currentSlotAction()      { return currentSlotAction; }
    public boolean isRenderingStereoEye() {
        return currentSlotAction == SLOT_RENDER_LEFT || currentSlotAction == SLOT_RENDER_RIGHT;
    }
    public int activeEyeIndex()         { return currentSlotAction == SLOT_RENDER_RIGHT ? 1 : 0; }

    public void captureAndPublishEye(RenderTarget mainTarget) {
        if (!cfg.enabled || mainTarget == null) return;
        GpuTexture src = mainTarget.getColorTexture();
        if (src == null) return;

        int w = src.getWidth(0);
        int h = src.getHeight(0);
        GpuFormat fmt = src.getFormat();
        if (w <= 0 || h <= 0) return;

        GpuTexture srcDepth = (cfg.depthSync && mainTarget.hasDepth()) ? mainTarget.getDepthTexture() : null;
        GpuFormat dFmt = (srcDepth != null && srcDepth.getWidth(0) == w && srcDepth.getHeight(0) == h)
                ? srcDepth.getFormat() : null;
        if (dFmt == null) srcDepth = null;

        ensureRingTextures(w, h, fmt, dFmt);

        if (!decoupledAttached && !decoupleFailed && nativeHandle != 0L) {
            NativeEmitter.setVrr(nativeHandle, effectiveVrrPaceHz(), cfg.vrrForce);
            int rc = NativeEmitter.presenterAttach(nativeHandle);
            if (rc == 0) {
                decoupledAttached = true;
                boolean vrr90 = isVrrLowRateProfile();
                NativeEmitter.presenterSetFlags(nativeHandle, cfg.swapEyes, cfg.calCard,
                        cfg.colMode, cfg.depthView, cfg.activeXtalk(vrr90));
                LOG.info("[nv3dvision] Decoupled 120Hz (60Hz/eye) Col-Shut1px Present Thread ATTACHED (pace={}Hz, mode={}, depthSync={})",
                        String.format("%.1f", effectiveVrrPaceHz()), cfg.colModeName(), cfg.depthSync);
            } else {
                decoupleFailed = true;
                LOG.error("[nv3dvision] Failed to attach decoupled EGL presenter (rc={})", rc);
            }
        }

        CommandEncoder enc = RenderSystem.getDevice().createCommandEncoder();
        boolean copyDepth = (srcDepth != null && ringDepth[writeSlot][0] != null && ringDepth[writeSlot][1] != null);
        depthSyncedActive = copyDepth;
        if (currentSlotAction == SLOT_RENDER_LEFT) {
            enc.copyTextureToTexture(src, ringTex[writeSlot][0], 0, 0, 0, 0, 0, w, h);
            if (copyDepth) {
                enc.copyTextureToTexture(srcDepth, ringDepth[writeSlot][0], 0, 0, 0, 0, 0, w, h);
            }
        } else if (currentSlotAction == SLOT_RENDER_RIGHT) {
            enc.copyTextureToTexture(src, ringTex[writeSlot][1], 0, 0, 0, 0, 0, w, h);
            if (copyDepth) {
                enc.copyTextureToTexture(srcDepth, ringDepth[writeSlot][1], 0, 0, 0, 0, 0, w, h);
            }
            publishCurrentWriteSlot(w, h, copyDepth);
        } else if (currentSlotAction == SLOT_RENDER_MONO_MENU) {
            enc.copyTextureToTexture(src, ringTex[writeSlot][0], 0, 0, 0, 0, 0, w, h);
            enc.copyTextureToTexture(src, ringTex[writeSlot][1], 0, 0, 0, 0, 0, w, h);
            if (copyDepth) {
                enc.copyTextureToTexture(srcDepth, ringDepth[writeSlot][0], 0, 0, 0, 0, 0, w, h);
                enc.copyTextureToTexture(srcDepth, ringDepth[writeSlot][1], 0, 0, 0, 0, 0, w, h);
            }
            publishCurrentWriteSlot(w, h, copyDepth);
        }
    }

    private void publishCurrentWriteSlot(int w, int h, boolean withDepth) {
        int glL = ringGlId[writeSlot][0];
        int glR = ringGlId[writeSlot][1];
        int dL = withDepth ? ringDepthGlId[writeSlot][0] : 0;
        int dR = withDepth ? ringDepthGlId[writeSlot][1] : 0;
        if (decoupledAttached && nativeHandle != 0L && glL != 0 && glR != 0) {
            boolean vrr90 = isVrrLowRateProfile();
            NativeEmitter.presenterPublish(nativeHandle, glL, glR, dL, dR, w, h,
                    cfg.swapEyes, cfg.calCard, cfg.colMode, cfg.depthView, cfg.activeXtalk(vrr90));
        }
        writeSlot = (writeSlot + 1) % RING_SLOTS;
        pairCountWindow++;

        if ((retiredTex != null || retiredDepth != null) && --retireCountdown <= 0) {
            if (retiredTex != null) { closeRingArray(retiredTex); retiredTex = null; }
            if (retiredDepth != null) { closeRingArray(retiredDepth); retiredDepth = null; }
        }
    }

    public void endDisplayFrame() {
        if (!cfg.enabled || !shouldPaceAfterFrame) return;
        shouldPaceAfterFrame = false;

        long pairPeriodNs = Math.round(1_000_000_000.0 / cfg.targetGameFps);
        long nowNs = NativeEmitter.monoNs();

        if (nextPairDeadlineNs == 0L) {
            nextPairDeadlineNs = nowNs + pairPeriodNs;
        } else {
            nextPairDeadlineNs += pairPeriodNs;
            if (nowNs - nextPairDeadlineNs > 2L * pairPeriodNs) {
                nextPairDeadlineNs = nowNs + pairPeriodNs;
            }
        }

        long rem = nextPairDeadlineNs - NativeEmitter.monoNs();
        while (rem > 500_000L) {
            LockSupport.parkNanos(rem - 400_000L);
            rem = nextPairDeadlineNs - NativeEmitter.monoNs();
        }
        while (NativeEmitter.monoNs() < nextPairDeadlineNs) {
            Thread.onSpinWait();
        }

        long afterNs = NativeEmitter.monoNs();
        if (rateWindowStartNs == 0L) {
            rateWindowStartNs = afterNs;
        } else {
            long dt = afterNs - rateWindowStartNs;
            if (dt >= 500_000_000L) {
                measuredStereoFps = (double) pairCountWindow / ((double) dt * 1e-9);
                pairCountWindow = 0;
                rateWindowStartNs = afterNs;
            }
        }
    }

    /* ---- NVIDIA 3D Vision Developer Guide Stereo Camera & Hand Math ---- */

    private float computeSafeEffectiveIpd(float m00) {
        /* GDC 2011 Real Eye Separation Safety Cap: screen-width infinity parallax = m00 * ipd / (2 * conv) <= 6.5% */
        float maxIpd = (2.0f * MAX_INF_PARALLAX_FRAC * cfg.convergenceBlocks) / Math.max(0.20f, Math.abs(m00));
        return Math.min(cfg.ipdBlocks, maxIpd);
    }

    public float effectiveInfParallaxPct() {
        float eff = computeSafeEffectiveIpd(snapM00);
        return (Math.abs(snapM00) * eff / (2.0f * cfg.convergenceBlocks)) * 100.0f;
    }

    public void setSeparationPercent(float pct) {
        float clamped = Math.max(0.5f, Math.min(6.5f, pct));
        float m00 = Math.max(0.20f, Math.abs(snapM00));
        cfg.ipdBlocks = (clamped * 0.01f) * 2.0f * cfg.convergenceBlocks / m00;
        markConfigDirtyAndSave();
    }

    public void applyCameraStereo(Camera camera, CameraRenderState state) {
        if (!isRenderingStereoEye() || state == null) return;

        int eye = activeEyeIndex();
        float eyeSign = (eye == 0) ? -1.0f : 1.0f;

        if (eye == 0) {
            snapPos = state.pos;
            snapXRot = state.xRot;
            snapYRot = state.yRot;
            snapLeft.set(camera.leftVector());
            snapOrientation.set(state.orientation);
            snapViewRot.set(state.viewRotationMatrix);
            snapProj.set(state.projectionMatrix);
            snapM00 = state.projectionMatrix.m00();
            lastEffIpd = computeSafeEffectiveIpd(snapM00);
            hasFrozenPose = true;
        } else if (hasFrozenPose) {
            state.xRot = snapXRot;
            state.yRot = snapYRot;
            state.orientation.set(snapOrientation);
            state.viewRotationMatrix.set(snapViewRot);
            state.projectionMatrix.set(snapProj);
        }

        double halfShift = -eyeSign * (double) lastEffIpd * 0.5;
        Vec3 eyePos = snapPos.add(
                (double) snapLeft.x * halfShift,
                (double) snapLeft.y * halfShift,
                (double) snapLeft.z * halfShift);
        state.pos = eyePos;
        state.blockPos = BlockPos.containing(eyePos);

        float m00 = state.projectionMatrix.m00();
        float shear = -eyeSign * m00 * (lastEffIpd / (2.0f * cfg.convergenceBlocks));
        state.projectionMatrix.m20(state.projectionMatrix.m20() + shear);

        Frustum eyeFrustum = null;
        if (!state.isFrustumCaptured) {
            eyeFrustum = new Frustum(state.viewRotationMatrix, new Matrix4f(state.projectionMatrix));
            eyeFrustum.prepare(eyePos.x, eyePos.y, eyePos.z);
            state.cullFrustum = eyeFrustum;
        }
        if (camera instanceof StereoCameraAccess access) {
            access.nv3d$setEyeCamera(eyePos, eyeFrustum);
        }
    }

    public void restoreCameraAfterEye(Camera camera) {
        if (camera instanceof StereoCameraAccess access) {
            access.nv3d$restoreCamera();
        }
    }

    public boolean shouldApplyHandStereo() {
        return cfg.enabled && cfg.handStereo && isRenderingStereoEye() && hasFrozenPose;
    }

    /**
     * NVISION08 + BPG-05394-001_v04 First-Person Hand Stereo Frustum:
     * Applies eye-space affine shear-translate M (m20 = -eyeSign * handIpd / (2*handConv), m30 = -eyeSign * handIpd/2)
     * directly to PoseStack's position matrix (leaving normals untouched per "Wrong is Right").
     * Places the wrist at screen depth (0.55 m -> zero screen-edge window violation) and extends held tools IN-SCREEN.
     */
    public void applyHandStereoMatrix(PoseStack poseStack) {
        if (!shouldApplyHandStereo() || poseStack == null) return;
        float eyeSign = (activeEyeIndex() == 0) ? -1.0f : 1.0f;
        float handIpd = lastEffIpd * HAND_IPD_SCALE;
        handStereoScratch.identity();
        handStereoScratch.m20(-eyeSign * (handIpd / (2.0f * HAND_CONV_BLOCKS)));
        handStereoScratch.m30(-eyeSign * (handIpd * 0.5f));
        poseStack.last().pose().mul(handStereoScratch);
    }

    /**
     * BPG-05394-001_v04 Laser-Sight 3D Crosshair with GDC 2011 [Conv/2, 100*Conv] comfort clamp
     * and smooth temporal EMA updated once per Left-eye frame so block-edge crossings never snap/blink.
     */
    public float computeCrosshairStereoShiftPx(int guiWidth) {
        if (!cfg.enabled || !cfg.crosshair3d || !isRenderingStereoEye() || !hasFrozenPose || guiWidth <= 0) {
            return 0.0f;
        }
        int eye = activeEyeIndex();
        if (eye == 0) {
            float targetDist = Math.min(32.0f, cfg.convergenceBlocks * 8.0f);
            Minecraft mc = Minecraft.getInstance();
            if (mc != null && mc.hitResult != null && mc.hitResult.getType() != HitResult.Type.MISS) {
                double d = mc.hitResult.getLocation().distanceTo(snapPos);
                if (Double.isFinite(d)) {
                    targetDist = (float) d;
                }
            }
            float minSafe = Math.max(0.65f, cfg.convergenceBlocks * 0.55f);
            float maxSafe = Math.min(64.0f, cfg.convergenceBlocks * 100.0f);
            targetDist = Math.max(minSafe, Math.min(maxSafe, targetDist));
            if (!Float.isFinite(smoothCrosshairDist)) smoothCrosshairDist = targetDist;
            else smoothCrosshairDist += 0.35f * (targetDist - smoothCrosshairDist);
        }
        float eyeSign = (eye == 0) ? -1.0f : 1.0f;
        return computeCrosshairShiftFormula(eyeSign, snapM00, lastEffIpd, cfg.convergenceBlocks, smoothCrosshairDist, guiWidth);
    }

    public static float computeCrosshairShiftFormula(
            float eyeSign, float m00, float ipd, float conv, float targetDist, int guiWidth) {
        float xNdc = -eyeSign * m00 * (ipd * 0.5f) * (1.0f / targetDist - 1.0f / conv);
        return xNdc * (guiWidth * 0.5f);
    }

    /* ---- Telemetry accessors ---- */

    public double measuredStereoFps() { return measuredStereoFps; }
    public double measuredPresentHz() { return nativeStats[13]; }
    public double presMaxDtMs()       { return nativeStats[14]; }
    public double presGlErrs()        { return nativeStats[15]; }
    public int    statVrrState()      { return (int) Math.round(nativeStats[16]); }
    public double statVrrTargetHz()   { return nativeStats[17]; }
    public double statCrystalHz()     { return nativeStats[18]; }
    public double detectedDispHz()    { return detectedDispHz; }
    public double statSent()          { return nativeStats[0]; }
    public double statErrs()          { return nativeStats[1]; }
    public double statUsbUs()         { return nativeStats[2]; }
    public double statJitterUs()      { return nativeStats[3]; }
    public double statEffShutterUs()  { return nativeStats[4]; }
    public double statDispPllHz()     { return nativeStats[5] > 1.0 ? nativeStats[5] : detectedDispHz; }
    public double statEmitHz()        { return nativeStats[6]; }
    public int    statResolvedSeq()   { return (int) Math.round(nativeStats[7]); }
    public boolean statHwEnabled()    { return nativeStats[8] > 0.5; }
    public boolean statHarmonic()     { return nativeStats[9] > 0.5 || !hasEmitter(); }
    public boolean statP1431InSpec()  { return nativeStats[10] > 0.5 || !hasEmitter(); }
    public double statReacquires()    { return nativeStats[11]; }
    public double statUsbPollHz()     { return nativeStats[20]; }
    public int    statPollDiv()       { return Math.max(1, (int) Math.round(nativeStats[21])); }

    public String vrrBadge() {
        return switch (statVrrState()) {
            case NativeEmitter.VRR_LOCKED   -> String.format("VRR %.0fHz", cfg.vrrSyncHz);
            case NativeEmitter.VRR_PROBING  -> String.format("VRR-PROBE %.0fHz", cfg.vrrSyncHz);
            case NativeEmitter.VRR_FALLBACK -> String.format("VSYNC %.0fHz", statDispPllHz());
            default                         -> String.format("SYNC %.0fHz", statDispPllHz());
        };
    }

    public String resolvedSeqLabel() {
        return switch (statResolvedSeq()) {
            case NativeEmitter.SEQ_HOLD2 -> "Hold-2";
            case NativeEmitter.SEQ_BFI   -> "BFI";
            case NativeEmitter.SEQ_ALT   -> "Alt";
            default                      -> cfg.seqName();
        };
    }

    /* ---- GPU Resource Management ---- */

    private static int glTexId(GpuTexture tex) {
        return (tex instanceof GlTexture gt) ? gt.glId() : 0;
    }

    private void ensureRingTextures(int w, int h, GpuFormat fmt, GpuFormat dFmt) {
        if (texW == w && texH == h && texFmt == fmt && depthFmt == dFmt && ringTex[0][0] != null) {
            return;
        }
        if (ringTex[0][0] != null || ringDepth[0][0] != null) {
            if (retiredTex != null) closeRingArray(retiredTex);
            if (retiredDepth != null) closeRingArray(retiredDepth);
            retiredTex = new GpuTexture[RING_SLOTS][2];
            retiredDepth = new GpuTexture[RING_SLOTS][2];
            for (int s = 0; s < RING_SLOTS; s++) {
                retiredTex[s][0] = ringTex[s][0];
                retiredTex[s][1] = ringTex[s][1];
                retiredDepth[s][0] = ringDepth[s][0];
                retiredDepth[s][1] = ringDepth[s][1];
                ringTex[s][0] = ringTex[s][1] = null;
                ringDepth[s][0] = ringDepth[s][1] = null;
                ringGlId[s][0] = ringGlId[s][1] = 0;
                ringDepthGlId[s][0] = ringDepthGlId[s][1] = 0;
            }
            retireCountdown = 3;
        }
        GpuDevice dev = RenderSystem.getDevice();
        for (int s = 0; s < RING_SLOTS; s++) {
            for (int e = 0; e < 2; e++) {
                ringTex[s][e] = dev.createTexture("nv3d_ring_" + s + "_" + e, TEX_USAGE, fmt, w, h, 1, 1);
                ringGlId[s][e] = glTexId(ringTex[s][e]);
                if (dFmt != null) {
                    try {
                        ringDepth[s][e] = dev.createTexture("nv3d_depth_" + s + "_" + e, TEX_USAGE, dFmt, w, h, 1, 1);
                        ringDepthGlId[s][e] = glTexId(ringDepth[s][e]);
                    } catch (Throwable t) {
                        LOG.warn("[nv3dvision] Per-eye depth texture allocation unsupported for {}: {}", dFmt, t.toString());
                        ringDepth[s][e] = null;
                        ringDepthGlId[s][e] = 0;
                    }
                }
            }
        }
        texW = w;
        texH = h;
        texFmt = fmt;
        depthFmt = dFmt;
        writeSlot = 0;
    }

    private static void closeRingArray(GpuTexture[][] arr) {
        for (int s = 0; s < arr.length; s++) {
            for (int e = 0; e < 2; e++) {
                if (arr[s][e] != null) {
                    arr[s][e].close();
                    arr[s][e] = null;
                }
            }
        }
    }

    private void releaseGpuResources() {
        closeRingArray(ringTex);
        closeRingArray(ringDepth);
        if (retiredTex != null) {
            closeRingArray(retiredTex);
            retiredTex = null;
        }
        if (retiredDepth != null) {
            closeRingArray(retiredDepth);
            retiredDepth = null;
        }
        texW = 0;
        texH = 0;
        texFmt = null;
        depthFmt = null;
        depthSyncedActive = false;
    }

    private static double queryMonitorHz(Minecraft mc) {
        try {
            if (mc != null && mc.getWindow() != null) {
                Monitor mon = mc.getWindow().findBestMonitor();
                if (mon != null) {
                    VideoMode vm = mon.currentMode();
                    if (vm != null && vm.getRefreshRate() >= 30.0f) {
                        return (double) vm.getRefreshRate();
                    }
                }
            }
        } catch (Throwable ignored) {
        }
        return 120.0;
    }
}
