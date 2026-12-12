package io.github.lasimeri.nv3dvision;

import com.mojang.blaze3d.platform.InputConstants;
import com.mojang.brigadier.arguments.DoubleArgumentType;
import com.mojang.brigadier.arguments.FloatArgumentType;
import com.mojang.brigadier.arguments.StringArgumentType;
import net.fabricmc.api.ClientModInitializer;
import net.fabricmc.fabric.api.client.command.v2.ClientCommandRegistrationCallback;
import net.fabricmc.fabric.api.client.command.v2.ClientCommands;
import net.fabricmc.fabric.api.client.command.v2.FabricClientCommandSource;
import net.fabricmc.fabric.api.client.event.lifecycle.v1.ClientLifecycleEvents;
import net.fabricmc.fabric.api.client.event.lifecycle.v1.ClientTickEvents;
import net.fabricmc.fabric.api.client.keymapping.v1.KeyMappingHelper;
import net.fabricmc.loader.api.FabricLoader;
import net.minecraft.client.KeyMapping;
import net.minecraft.client.Minecraft;
import net.minecraft.network.chat.Component;
import net.minecraft.resources.Identifier;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;

/**
 * Fabric 26.3 client initializer for NVIDIA 3D Vision 2 (v4.8.0).
 * Wires VRR-locked 3D sync, Col-Shut1px, NVIDIA Developer Guide stereo controls, and /stereo3d commands.
 */
public final class Nv3dVisionClient implements ClientModInitializer {
    private static final Logger LOG = LoggerFactory.getLogger("nv3dvision");

    private static final KeyMapping.Category CAT_STEREO =
            KeyMapping.Category.register(Identifier.fromNamespaceAndPath("nv3dvision", "stereo"));

    private static KeyMapping keyToggle3d;
    private static KeyMapping keyCalCard;
    private static KeyMapping keyCycleSeq;
    private static KeyMapping keyCycleColMode;
    private static KeyMapping keySwapEyes;
    private static KeyMapping keyPhaseDec;
    private static KeyMapping keyPhaseInc;
    private static KeyMapping keyShutterDec;
    private static KeyMapping keyShutterInc;
    private static KeyMapping keyXtalkDec;
    private static KeyMapping keyXtalkInc;

    @Override
    public void onInitializeClient() {
        StereoEngine.get().init(FabricLoader.getInstance().getConfigDir());

        keyCycleColMode = KeyMappingHelper.registerKeyMapping(new KeyMapping(
                "key.nv3dvision.colmode", InputConstants.Type.KEYBOARD, InputConstants.KEY_F6, CAT_STEREO));
        keySwapEyes = KeyMappingHelper.registerKeyMapping(new KeyMapping(
                "key.nv3dvision.swapeyes", InputConstants.Type.KEYBOARD, InputConstants.KEY_F7, CAT_STEREO));
        keyToggle3d = KeyMappingHelper.registerKeyMapping(new KeyMapping(
                "key.nv3dvision.toggle", InputConstants.Type.KEYBOARD, InputConstants.KEY_F8, CAT_STEREO));
        keyCalCard = KeyMappingHelper.registerKeyMapping(new KeyMapping(
                "key.nv3dvision.calcard", InputConstants.Type.KEYBOARD, InputConstants.KEY_F9, CAT_STEREO));
        keyCycleSeq = KeyMappingHelper.registerKeyMapping(new KeyMapping(
                "key.nv3dvision.cycleseq", InputConstants.Type.KEYBOARD, InputConstants.KEY_F10, CAT_STEREO));
        keyPhaseDec = KeyMappingHelper.registerKeyMapping(new KeyMapping(
                "key.nv3dvision.phase_dec", InputConstants.Type.KEYBOARD, InputConstants.KEY_SEMICOLON, CAT_STEREO));
        keyPhaseInc = KeyMappingHelper.registerKeyMapping(new KeyMapping(
                "key.nv3dvision.phase_inc", InputConstants.Type.KEYBOARD, InputConstants.KEY_APOSTROPHE, CAT_STEREO));
        keyShutterDec = KeyMappingHelper.registerKeyMapping(new KeyMapping(
                "key.nv3dvision.shutter_dec", InputConstants.Type.KEYBOARD, InputConstants.KEY_LBRACKET, CAT_STEREO));
        keyShutterInc = KeyMappingHelper.registerKeyMapping(new KeyMapping(
                "key.nv3dvision.shutter_inc", InputConstants.Type.KEYBOARD, InputConstants.KEY_RBRACKET, CAT_STEREO));
        keyXtalkDec = KeyMappingHelper.registerKeyMapping(new KeyMapping(
                "key.nv3dvision.xtalk_dec", InputConstants.Type.KEYBOARD, InputConstants.KEY_COMMA, CAT_STEREO));
        keyXtalkInc = KeyMappingHelper.registerKeyMapping(new KeyMapping(
                "key.nv3dvision.xtalk_inc", InputConstants.Type.KEYBOARD, InputConstants.KEY_PERIOD, CAT_STEREO));

        ClientTickEvents.END_CLIENT_TICK.register(Nv3dVisionClient::onClientTick);
        ClientLifecycleEvents.CLIENT_STOPPING.register(mc -> StereoEngine.get().shutdown());
        ClientCommandRegistrationCallback.EVENT.register((dispatcher, registryAccess) ->
                registerCommands(dispatcher));

        LOG.info("[nv3dvision] Initialized v4.8.0 (GPU timeslice glFlush preemption slicer, 5-slot Pigeonhole ring, CLOCK_MONOTONIC lockstep, shutter overlap guard, 8 output modes, async PBO+SWAR colorprobe)");
    }

    private static void onClientTick(Minecraft mc) {
        StereoEngine eng = StereoEngine.get();
        StereoConfig cfg = eng.config();

        String hwMsg = eng.pollHardwareControls();
        if (hwMsg != null) {
            toast(mc, hwMsg);
        }

        while (keyCycleColMode.consumeClick()) {
            cfg.colMode = (cfg.colMode + 1) % NativeEmitter.COL_MODE_COUNT;
            eng.markConfigDirtyAndSave();
            toast(mc, "Output Mode: " + cfg.colModeName());
        }
        while (keyToggle3d.consumeClick()) {
            eng.setEnabled(!cfg.enabled);
            toast(mc, "3D Vision: " + (cfg.enabled ? "ON" : "OFF"));
        }
        while (keyCalCard.consumeClick()) {
            cfg.calCard = !cfg.calCard;
            eng.markConfigDirtyAndSave();
            toast(mc, "4K Col-Masked Optical Calibration Card (L / R): " + (cfg.calCard ? "ON" : "OFF"));
        }
        while (keyCycleSeq.consumeClick()) {
            cfg.seqMode = (cfg.seqMode + 1) & 3;
            eng.markConfigDirtyAndSave();
            toast(mc, "Cadence: " + cfg.seqName() + " (resolved: " + eng.resolvedSeqLabel() + ")");
        }
        while (keySwapEyes.consumeClick()) {
            eng.swapEyesAndReacquire();
            toast(mc, "Eye Order: " + (cfg.swapEyes ? "SWAPPED (R/L)" : "NORMAL (L/R)"));
        }
        while (keyPhaseDec.consumeClick()) {
            double cyc = 2.0e6 / Math.max(30.0, eng.statEmitHz() > 1.0 ? eng.statEmitHz() : 90.0);
            double ph = ((cfg.phaseUs - 250.0) % cyc + cyc) % cyc;
            cfg.phaseUs = ph;
            eng.markConfigDirtyAndSave();
            toast(mc, String.format("Shutter Phase: %.0f us", ph));
        }
        while (keyPhaseInc.consumeClick()) {
            double cyc = 2.0e6 / Math.max(30.0, eng.statEmitHz() > 1.0 ? eng.statEmitHz() : 90.0);
            double ph = (cfg.phaseUs + 250.0) % cyc;
            cfg.phaseUs = ph;
            eng.markConfigDirtyAndSave();
            toast(mc, String.format("Shutter Phase: %.0f us", ph));
        }
        while (keyShutterDec.consumeClick()) {
            double sh = Math.max(250.0, cfg.shutterUs - 100.0);
            cfg.shutterUs = sh;
            eng.markConfigDirtyAndSave();
            toast(mc, String.format("Shutter Width: %.0f us", sh));
        }
        while (keyShutterInc.consumeClick()) {
            double dispHz = (cfg.vrrSyncHz >= 30.0) ? cfg.vrrSyncHz : eng.detectedDispHz();
            double maxSh = NativeEmitter.maxShutterUs(dispHz, cfg.seqMode, cfg.emitOverrideHz);
            double sh = Math.min(maxSh, cfg.shutterUs + 100.0);
            cfg.shutterUs = sh;
            eng.markConfigDirtyAndSave();
            toast(mc, String.format("Shutter Width: %.0f us (max %.0f us)", sh, maxSh));
        }
        while (keyXtalkDec.consumeClick()) {
            float xt = Math.max(0.0f, Math.round((cfg.xtalk - 0.01f) * 100.0f) / 100.0f);
            cfg.xtalk = xt;
            eng.markConfigDirtyAndSave();
            toast(mc, String.format("Crosstalk Cancel: %.0f%%", xt * 100.0f));
        }
        while (keyXtalkInc.consumeClick()) {
            float xt = Math.min(0.18f, Math.round((cfg.xtalk + 0.01f) * 100.0f) / 100.0f);
            cfg.xtalk = xt;
            eng.markConfigDirtyAndSave();
            toast(mc, String.format("Crosstalk Cancel: %.0f%%", xt * 100.0f));
        }
    }

    private static void toast(Minecraft mc, String msg) {
        if (mc != null && mc.player != null) {
            mc.player.sendOverlayMessage(Component.literal("[NV3D] " + msg));
        }
    }

    private static void registerCommands(
            com.mojang.brigadier.CommandDispatcher<FabricClientCommandSource> d) {
        d.register(ClientCommands.literal("stereo3d")
                .executes(ctx -> { sendStatus(ctx.getSource()); return 1; })
                .then(ClientCommands.literal("status").executes(ctx -> { sendStatus(ctx.getSource()); return 1; }))
                .then(ClientCommands.literal("on").executes(ctx -> {
                    StereoEngine.get().setEnabled(true);
                    ctx.getSource().sendFeedback(Component.literal("[NV3D] 3D Vision ENABLED"));
                    return 1;
                }))
                .then(ClientCommands.literal("off").executes(ctx -> {
                    StereoEngine.get().setEnabled(false);
                    ctx.getSource().sendFeedback(Component.literal("[NV3D] 3D Vision DISABLED (0x1b=0x00)"));
                    return 1;
                }))
                .then(ClientCommands.literal("toggle").executes(ctx -> {
                    StereoEngine eng = StereoEngine.get();
                    eng.setEnabled(!eng.isActive());
                    ctx.getSource().sendFeedback(Component.literal("[NV3D] 3D Vision " + (eng.isActive() ? "ON" : "OFF")));
                    return 1;
                }))
                .then(ClientCommands.literal("reconnect").executes(ctx -> {
                    boolean ok = StereoEngine.get().connectEmitter();
                    ctx.getSource().sendFeedback(Component.literal("[NV3D] Emitter reconnect: "
                            + (ok ? "CONNECTED (0955:0007)" : "NOT FOUND")));
                    return ok ? 1 : 0;
                }))
                .then(ClientCommands.literal("swap").executes(ctx -> {
                    StereoEngine eng = StereoEngine.get();
                    eng.swapEyesAndReacquire();
                    ctx.getSource().sendFeedback(Component.literal("[NV3D] Eyes: "
                            + (eng.config().swapEyes ? "SWAPPED (R/L)" : "NORMAL (L/R)") + " (0x140D reacquired)"));
                    return 1;
                }))
                .then(ClientCommands.literal("hud").executes(ctx -> {
                    StereoEngine eng = StereoEngine.get();
                    eng.config().hudOverlay = !eng.config().hudOverlay;
                    eng.markConfigDirtyAndSave();
                    ctx.getSource().sendFeedback(Component.literal("[NV3D] HUD Overlay: "
                            + (eng.config().hudOverlay ? "ON" : "OFF")));
                    return 1;
                }))
                .then(ClientCommands.literal("crosshair").executes(ctx -> {
                    StereoEngine eng = StereoEngine.get();
                    eng.config().crosshair3d = !eng.config().crosshair3d;
                    eng.markConfigDirtyAndSave();
                    ctx.getSource().sendFeedback(Component.literal("[NV3D] 3D Laser-Sight Crosshair: "
                            + (eng.config().crosshair3d ? "ON" : "OFF")));
                    return 1;
                }))
                .then(ClientCommands.literal("hand").executes(ctx -> {
                    StereoEngine eng = StereoEngine.get();
                    eng.config().handStereo = !eng.config().handStereo;
                    eng.markConfigDirtyAndSave();
                    ctx.getSource().sendFeedback(Component.literal("[NV3D] First-Person 3D Hand Stereo: "
                            + (eng.config().handStereo ? "ON" : "OFF")));
                    return 1;
                }))
                .then(ClientCommands.literal("cal").executes(ctx -> {
                    StereoEngine eng = StereoEngine.get();
                    eng.config().calCard = !eng.config().calCard;
                    eng.markConfigDirtyAndSave();
                    ctx.getSource().sendFeedback(Component.literal("[NV3D] 4K Col-Masked Optical Calibration Card: "
                            + (eng.config().calCard ? "ON" : "OFF")));
                    return 1;
                }))
                .then(ClientCommands.literal("colorprobe")
                        .executes(ctx -> {
                            StereoEngine eng = StereoEngine.get();
                            boolean next = !eng.isColorProbeEnabled();
                            eng.setColorProbe(next);
                            ctx.getSource().sendFeedback(Component.literal("[NV3D] Async PBO+SWAR GPU RGB Color Probe: "
                                    + (next ? "ON (logging L/R RGB & green-excess @ ~9 Hz to launcher_log.txt + HUD)" : "OFF")));
                            return 1;
                        })
                        .then(ClientCommands.literal("on").executes(ctx -> {
                            StereoEngine.get().setColorProbe(true);
                            ctx.getSource().sendFeedback(Component.literal("[NV3D] Async PBO+SWAR GPU RGB Color Probe: ON"));
                            return 1;
                        }))
                        .then(ClientCommands.literal("off").executes(ctx -> {
                            StereoEngine.get().setColorProbe(false);
                            ctx.getSource().sendFeedback(Component.literal("[NV3D] Async PBO+SWAR GPU RGB Color Probe: OFF"));
                            return 1;
                        })))
                .then(ClientCommands.literal("vrr")
                        .then(ClientCommands.literal("off").executes(ctx -> {
                            StereoEngine eng = StereoEngine.get();
                            eng.config().vrrSyncHz = 0.0;
                            eng.config().vrrForce = false;
                            eng.markConfigDirtyAndSave();
                            ctx.getSource().sendFeedback(Component.literal("[NV3D] Display-locked: one frame per compositor cycle (CPU pacer off)"));
                            return 1;
                        }))
                        .then(ClientCommands.literal("auto").executes(ctx -> {
                            StereoEngine eng = StereoEngine.get();
                            eng.config().vrrSyncHz = 0.0;
                            eng.config().vrrForce = false;
                            eng.config().targetGameFps = 24.0;
                            eng.markConfigDirtyAndSave();
                            ctx.getSource().sendFeedback(Component.literal("[NV3D] AUTO = display-locked: one frame per compositor cycle at the panel's own rate, 24.00 FPS game (3:1 on a 144 Hz mode)"));
                            return 1;
                        }))
                        .then(ClientCommands.literal("force")
                                .then(ClientCommands.argument("hz", DoubleArgumentType.doubleArg(30.0, 180.0))
                                        .executes(ctx -> {
                                            double hz = DoubleArgumentType.getDouble(ctx, "hz");
                                            StereoEngine eng = StereoEngine.get();
                                            eng.config().vrrSyncHz = hz;
                                            eng.config().vrrForce = true;
                                            eng.markConfigDirtyAndSave();
                                            ctx.getSource().sendFeedback(Component.literal(
                                                    String.format("[NV3D] VRR Pacer FORCED to %.2f Hz (%.2f Hz/eye Alt, bypassing quantization fallback)", hz, hz * 0.5)));
                                            return 1;
                                        })))
                        .then(ClientCommands.argument("hz", DoubleArgumentType.doubleArg(30.0, 180.0))
                                .executes(ctx -> {
                                    double hz = DoubleArgumentType.getDouble(ctx, "hz");
                                    StereoEngine eng = StereoEngine.get();
                                    eng.config().vrrSyncHz = hz;
                                    eng.config().vrrForce = false;
                                    eng.markConfigDirtyAndSave();
                                    ctx.getSource().sendFeedback(Component.literal(
                                            String.format("[NV3D] VRR Pacer target set to %.2f Hz (%.2f Hz/eye Alt, CPU-paced: the compositor sets the display intervals, expect jitter)", hz, hz * 0.5)));
                                    return 1;
                                })))
                .then(ClientCommands.literal("eye-hz")
                        .then(ClientCommands.argument("hz", DoubleArgumentType.doubleArg(30.0, 90.0))
                                .executes(ctx -> {
                                    double eyeHz = DoubleArgumentType.getDouble(ctx, "hz");
                                    double altHz = eyeHz * 2.0;
                                    StereoEngine eng = StereoEngine.get();
                                    StereoConfig c = eng.config();
                                    c.vrrSyncHz = altHz;
                                    c.vrrForce = false;
                                    c.seqMode = NativeEmitter.SEQ_ALT;
                                    c.emitOverrideHz = 0.0;
                                    eng.markConfigDirtyAndSave();
                                    ctx.getSource().sendFeedback(Component.literal(
                                            String.format("[NV3D] Per-eye switching set to %.2f Hz/eye -> %.2f Hz Alt VRR (%.2f Hz pair sync)%s",
                                                    eyeHz, altHz, eyeHz,
                                                    altHz < 85.0 ? " (WARN: <85 Hz alt may drop on P1431)" : "")));
                                    return 1;
                                })))
                .then(ClientCommands.literal("mode")
                        .then(ClientCommands.argument("name", StringArgumentType.word())
                                .executes(ctx -> {
                                    String m = StringArgumentType.getString(ctx, "name").toLowerCase();
                                    int cm = switch (m) {
                                        case "col1px", "1px", "col-shut1px" -> NativeEmitter.COL_SHUT_1PX;
                                        case "col2px", "2px", "col-shut2px" -> NativeEmitter.COL_SHUT_2PX;
                                        case "full", "full-shut"            -> NativeEmitter.COL_FULL_SHUT;
                                        case "sbs", "full-sbs", "3840x1080" -> NativeEmitter.COL_FULL_SBS;
                                        case "row1px", "row-shut1px", "row" -> NativeEmitter.COL_ROW_1PX;
                                        case "row2px", "row-shut2px"        -> NativeEmitter.COL_ROW_2PX;
                                        case "check1px", "chk1px", "check"  -> NativeEmitter.COL_CHK_1PX;
                                        case "check2px", "chk2px", "check2" -> NativeEmitter.COL_CHK_2PX;
                                        default                             -> -1;
                                    };
                                    if (cm < 0) {
                                        ctx.getSource().sendError(Component.literal("[NV3D] Use: col1px | col2px | full | sbs | row1px | row2px | check1px | check2px"));
                                        return 0;
                                    }
                                    StereoEngine eng = StereoEngine.get();
                                    eng.config().colMode = cm;
                                    eng.markConfigDirtyAndSave();
                                    ctx.getSource().sendFeedback(Component.literal("[NV3D] Output Mode set to " + eng.config().colModeName()));
                                    return 1;
                                })))
                .then(ClientCommands.literal("render")
                        .then(ClientCommands.argument("pipeline", StringArgumentType.word())
                                .executes(ctx -> {
                                    String p = StringArgumentType.getString(ctx, "pipeline").toLowerCase();
                                    int rm = switch (p) {
                                        case "dual", "geo"                   -> NativeEmitter.RENDER_DUAL;
                                        case "dibr", "dibr-z", "z"           -> NativeEmitter.RENDER_DIBR_Z;
                                        case "dibr-dav2", "dav2", "ai"       -> NativeEmitter.RENDER_DIBR_DAV2;
                                        default                              -> -1;
                                    };
                                    if (rm < 0) {
                                        ctx.getSource().sendError(Component.literal("[NV3D] Use: dual | dibr-z | dibr-dav2"));
                                        return 0;
                                    }
                                    StereoEngine eng = StereoEngine.get();
                                    eng.config().renderMode = rm;
                                    eng.markConfigDirtyAndSave();
                                    ctx.getSource().sendFeedback(Component.literal(
                                            "[NV3D] Stereo Render Pipeline: " + eng.config().renderModeName()
                                                    + (rm == NativeEmitter.RENDER_DIBR_DAV2
                                                    ? " (async TensorRT FP16 Depth Anything V2 + temporal stab + occlusion inpaint)"
                                                    : (rm == NativeEmitter.RENDER_DIBR_Z
                                                    ? " (single-pass exact D32F GPU Z-buffer + temporal stab + occlusion inpaint)"
                                                    : " (true dual-pass off-axis geometry)"))));
                                    return 1;
                                })))
                .then(ClientCommands.literal("stab")
                        .then(ClientCommands.argument("alpha", FloatArgumentType.floatArg(0.0f, 0.95f))
                                .executes(ctx -> {
                                    float a = FloatArgumentType.getFloat(ctx, "alpha");
                                    StereoEngine eng = StereoEngine.get();
                                    eng.config().depthStab = a;
                                    eng.markConfigDirtyAndSave();
                                    ctx.getSource().sendFeedback(Component.literal(
                                            String.format("[NV3D] Temporal Depth Stabilization alpha = %.2f", a)));
                                    return 1;
                                })))
                .then(ClientCommands.literal("sbs-aspect")
                        .then(ClientCommands.literal("3840x1080").executes(ctx -> {
                            StereoEngine eng = StereoEngine.get();
                            eng.config().sbsExact1080 = true;
                            eng.markConfigDirtyAndSave();
                            ctx.getSource().sendFeedback(Component.literal("[NV3D] Full-SBS aspect locked to exact 3840x1080 (16:9+16:9)"));
                            return 1;
                        }))
                        .then(ClientCommands.literal("full").executes(ctx -> {
                            StereoEngine eng = StereoEngine.get();
                            eng.config().sbsExact1080 = false;
                            eng.markConfigDirtyAndSave();
                            ctx.getSource().sendFeedback(Component.literal("[NV3D] Full-SBS aspect set to full window height"));
                            return 1;
                        })))
                .then(ClientCommands.literal("xtalk")
                        .then(ClientCommands.argument("percent", FloatArgumentType.floatArg(0.0f, 18.0f))
                                .executes(ctx -> {
                                    float pct = FloatArgumentType.getFloat(ctx, "percent");
                                    StereoEngine eng = StereoEngine.get();
                                    eng.config().xtalk = pct * 0.01f;
                                    eng.markConfigDirtyAndSave();
                                    ctx.getSource().sendFeedback(Component.literal(
                                            String.format("[NV3D] Linear-RGB Crosstalk Cancel = %.1f%%", pct)));
                                    return 1;
                                })))
                .then(ClientCommands.literal("sep")
                        .then(ClientCommands.argument("percent", FloatArgumentType.floatArg(0.5f, 6.5f))
                                .executes(ctx -> {
                                    float pct = FloatArgumentType.getFloat(ctx, "percent");
                                    StereoEngine eng = StereoEngine.get();
                                    eng.setSeparationPercent(pct);
                                    ctx.getSource().sendFeedback(Component.literal(
                                            String.format("[NV3D] Infinity Separation = %.2f%% (IPD=%.3f, Conv=%.2f)",
                                                    eng.effectiveInfParallaxPct(), eng.config().ipdBlocks, eng.config().convergenceBlocks)));
                                    return 1;
                                })))
                .then(ClientCommands.literal("preset")
                        .then(ClientCommands.literal("g70nc90").executes(ctx -> {
                            StereoEngine eng = StereoEngine.get();
                            StereoConfig c = eng.config();
                            c.colMode = NativeEmitter.COL_SHUT_1PX;
                            c.vrrSyncHz = 90.0;
                            c.vrrForce = false;
                            c.seqMode = NativeEmitter.SEQ_ALT;
                            c.emitOverrideHz = 0.0;
                            c.phaseUs = 14250.0;
                            c.shutterUs = 2800.0;
                            c.xtalk = 0.00f;
                            c.targetGameFps = 30.0;
                            eng.markConfigDirtyAndSave();
                            ctx.getSource().sendFeedback(Component.literal(
                                    "[NV3D] Applied G70NC 90Hz VRR preset: Col-Shut1px, VRR 90.00Hz Alt, ph=14250us, sh=2800us, xt=0%, 30.00 FPS"));
                            return 1;
                        }))
                        .then(ClientCommands.literal("g70nc120").executes(ctx -> {
                            StereoEngine eng = StereoEngine.get();
                            StereoConfig c = eng.config();
                            c.colMode = NativeEmitter.COL_SHUT_1PX;
                            c.vrrSyncHz = 0.0;
                            c.vrrForce = false;
                            c.seqMode = NativeEmitter.SEQ_ALT;
                            c.emitOverrideHz = 0.0;
                            c.phaseUs = 5000.0;
                            c.shutterUs = 1200.0;
                            c.xtalk = 0.00f;
                            c.targetGameFps = 30.0;
                            eng.markConfigDirtyAndSave();
                            ctx.getSource().sendFeedback(Component.literal(
                                    "[NV3D] Applied G70NC 120Hz lockstep preset: Col-Shut1px, 120Hz Alt sync (60Hz/eye shutter) + 30.00 Hz/eye game, ph=5000us, sh=1200us, xt=0%"));
                            return 1;
                        }))
                        .then(ClientCommands.literal("g70nc144").executes(ctx -> {
                            StereoEngine eng = StereoEngine.get();
                            StereoConfig c = eng.config();
                            c.colMode = NativeEmitter.COL_SHUT_1PX;
                            c.vrrSyncHz = 0.0;
                            c.vrrForce = false;
                            c.seqMode = NativeEmitter.SEQ_ALT;
                            c.emitOverrideHz = 0.0;
                            c.phaseUs = 3800.0;
                            c.shutterUs = 2200.0;
                            c.xtalk = 0.04f;
                            c.targetGameFps = 24.0;
                            eng.markConfigDirtyAndSave();
                            ctx.getSource().sendFeedback(Component.literal(
                                    "[NV3D] Applied G70NC 144Hz preset: Col-Shut1px, 144 Hz mode Alt (72 Hz/eye, 48 Hz sync), ph=3800us, sh=2200us, xt=4%, 24.00 FPS"));
                            return 1;
                        })))
                .then(ClientCommands.literal("fps")
                        .then(ClientCommands.argument("rate", DoubleArgumentType.doubleArg(10.0, 120.0))
                                .executes(ctx -> {
                                    double r = DoubleArgumentType.getDouble(ctx, "rate");
                                    StereoEngine eng = StereoEngine.get();
                                    eng.config().targetGameFps = r;
                                    eng.markConfigDirtyAndSave();
                                    ctx.getSource().sendFeedback(Component.literal(
                                            String.format("[NV3D] Target stereo game FPS set to %.2f", r)));
                                    return 1;
                                })))
                .then(ClientCommands.literal("poll")
                        .then(ClientCommands.literal("auto").executes(ctx -> {
                            StereoEngine eng = StereoEngine.get();
                            eng.config().emitOverrideHz = 0.0;
                            eng.markConfigDirtyAndSave();
                            ctx.getSource().sendFeedback(Component.literal(
                                    "[NV3D] Emitter polling set to VRR/VSync-Harmonic AUTO"));
                            return 1;
                        }))
                        .then(ClientCommands.argument("hz", DoubleArgumentType.doubleArg(30.0, 180.0))
                                .executes(ctx -> {
                                    double hz = DoubleArgumentType.getDouble(ctx, "hz");
                                    StereoEngine eng = StereoEngine.get();
                                    eng.config().emitOverrideHz = hz;
                                    eng.markConfigDirtyAndSave();
                                    ctx.getSource().sendFeedback(Component.literal(
                                            String.format("[NV3D] Emitter polling forced to %.2f Hz (%.2f Hz/eye)%s",
                                                    hz, hz * 0.5, hz < 85.0 ? " (WARN: <85Hz is below P1431 shutter lock floor!)" : "")));
                                    return 1;
                                })))
                .then(ClientCommands.literal("seq")
                        .then(ClientCommands.argument("mode", StringArgumentType.word())
                                .executes(ctx -> {
                                    String m = StringArgumentType.getString(ctx, "mode").toLowerCase();
                                    int seq = switch (m) {
                                        case "hold2", "hold" -> NativeEmitter.SEQ_HOLD2;
                                        case "bfi"           -> NativeEmitter.SEQ_BFI;
                                        case "alt"           -> NativeEmitter.SEQ_ALT;
                                        case "auto"          -> NativeEmitter.SEQ_AUTO;
                                        default              -> -1;
                                    };
                                    if (seq < 0) {
                                        ctx.getSource().sendError(Component.literal("[NV3D] Use: auto | alt | hold2 | bfi"));
                                        return 0;
                                    }
                                    StereoEngine eng = StereoEngine.get();
                                    eng.config().seqMode = seq;
                                    eng.markConfigDirtyAndSave();
                                    ctx.getSource().sendFeedback(Component.literal("[NV3D] Cadence set to " + eng.config().seqName()));
                                    return 1;
                                })))
                .then(ClientCommands.literal("phase")
                        .then(ClientCommands.argument("us", DoubleArgumentType.doubleArg(0.0, 35000.0))
                                .executes(ctx -> {
                                    double v = DoubleArgumentType.getDouble(ctx, "us");
                                    StereoEngine eng = StereoEngine.get();
                                    eng.config().phaseUs = v;
                                    eng.markConfigDirtyAndSave();
                                    ctx.getSource().sendFeedback(Component.literal(
                                            String.format("[NV3D] Phase = %.0f us", v)));
                                    return 1;
                                })))
                .then(ClientCommands.literal("shutter")
                        .then(ClientCommands.argument("us", DoubleArgumentType.doubleArg(250.0, 16000.0))
                                .executes(ctx -> {
                                    double v = DoubleArgumentType.getDouble(ctx, "us");
                                    StereoEngine eng = StereoEngine.get();
                                    eng.config().shutterUs = v;
                                    eng.markConfigDirtyAndSave();
                                    ctx.getSource().sendFeedback(Component.literal(
                                            String.format("[NV3D] Shutter = %.0f us", v)));
                                    return 1;
                                })))
                .then(ClientCommands.literal("ipd")
                        .then(ClientCommands.argument("blocks", FloatArgumentType.floatArg(0.01f, 0.60f))
                                .executes(ctx -> {
                                    float v = FloatArgumentType.getFloat(ctx, "blocks");
                                    StereoEngine eng = StereoEngine.get();
                                    eng.config().ipdBlocks = v;
                                    eng.markConfigDirtyAndSave();
                                    ctx.getSource().sendFeedback(Component.literal(
                                            String.format("[NV3D] IPD = %.3f blocks (inf sep %.2f%%)", v, eng.effectiveInfParallaxPct())));
                                    return 1;
                                })))
                .then(ClientCommands.literal("conv")
                        .then(ClientCommands.argument("blocks", FloatArgumentType.floatArg(0.75f, 64.0f))
                                .executes(ctx -> {
                                    float v = FloatArgumentType.getFloat(ctx, "blocks");
                                    StereoEngine eng = StereoEngine.get();
                                    eng.config().convergenceBlocks = v;
                                    eng.markConfigDirtyAndSave();
                                    ctx.getSource().sendFeedback(Component.literal(
                                            String.format("[NV3D] Convergence = %.2f blocks (inf sep %.2f%%)", v, eng.effectiveInfParallaxPct())));
                                    return 1;
                                })))
        );
    }

    private static void sendStatus(FabricClientCommandSource src) {
        StereoEngine eng = StereoEngine.get();
        StereoConfig cfg = eng.config();
        double ehz = eng.statEmitHz();
        String dibrInfo = cfg.renderMode == NativeEmitter.RENDER_DUAL ? "Dual"
                : String.format("%s(stab=%.2f%s)", cfg.renderModeName(), cfg.depthStab,
                cfg.renderMode == NativeEmitter.RENDER_DIBR_DAV2
                        ? (eng.statDav2Ready() ? String.format(",DAv2=%.1fms", eng.statDav2Ms()) : ",DAv2=fallback-Z")
                        : "");
        double ovlpUs = eng.shutterOverlapUs();
        String ovlpStr = ovlpUs > 50.0 ? String.format(" [!OVLP +%.1fms!]", ovlpUs * 1e-3) : "";
        src.sendFeedback(Component.literal(String.format(
                "[NV3D v4.8.0] %s [%s] (%s | %s xt=%.0f%%) | Game %.2f/%.0f FPS | Pres %.2f Hz (max %.1fms) | PLL %.2f Hz | IR %.2f Hz (%.2f/e) [%s%s%s] | USB %.1fus (sent %.0f err %.0f rea %.0f jit %.1fus) | Sep=%.2f%% IPD=%.3f Conv=%.1f Ph=%.0f Sh=%.0f%s %s 3DX=%s Hand3D=%s | Display %.3f Hz (measured%s) jitter %.0fus commit->display %.1fms steps %.0f discarded %.0f",
                cfg.enabled ? (eng.isDecoupledAttached() ? "DECOUPLED" : "FALLBACK") : "OFF",
                eng.vrrBadge(),
                cfg.colModeName(), dibrInfo, cfg.xtalk * 100.0f,
                eng.measuredStereoFps(), cfg.targetGameFps,
                eng.measuredPresentHz(), eng.presMaxDtMs(), eng.statDispPllHz(),
                ehz, ehz * 0.5, eng.resolvedSeqLabel(),
                eng.statP1431InSpec() ? "" : " SUB-SPEC<85Hz!",
                eng.statHarmonic() ? "" : " NON-HARM!",
                eng.statUsbUs(), eng.statSent(), eng.statErrs(), eng.statReacquires(), eng.statJitterUs(),
                eng.effectiveInfParallaxPct(), cfg.ipdBlocks, cfg.convergenceBlocks,
                cfg.phaseUs, eng.statEffShutterUs(), ovlpStr,
                cfg.swapEyes ? "R/L" : "L/R",
                cfg.crosshair3d ? "ON" : "OFF",
                cfg.handStereo ? "ON" : "OFF",
                eng.statDisplayHz(), eng.statFeedbackOk() ? "" : ", NO FEEDBACK: swap-time fallback",
                eng.statDisplayJitterUs(), eng.statDisplayLatencyMs(), eng.statDisplaySteps(), eng.statDiscarded()
        )));
    }
}
