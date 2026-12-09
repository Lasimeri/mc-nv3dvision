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
 * Fabric 26.3 client initializer for NVIDIA 3D Vision 2 (v4.1.0).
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

        LOG.info("[nv3dvision] Initialized v5.0.1 (exact 120.00 Hz = 60.00 Hz/eye, decimated 60 Hz USB 0xAA sync [30-60 Hz poll_div>=2], swapped R/L, per-eye hardware depth & Iris temporal sync, Col-Shut1px xt=0%, hwControls=opt-in)");
    }

    private static void onClientTick(Minecraft mc) {
        StereoEngine eng = StereoEngine.get();
        StereoConfig cfg = eng.config();
        boolean vrr90 = eng.isVrrLowRateProfile();

        String hwMsg = eng.pollHardwareControls();
        if (hwMsg != null) {
            toast(mc, hwMsg);
        }

        while (keyCycleColMode.consumeClick()) {
            cfg.colMode = (cfg.colMode + 1) % 3;
            eng.markConfigDirtyAndSave();
            toast(mc, "Optical Mode: " + cfg.colModeName());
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
            double ph = ((cfg.activePhaseUs(vrr90) - 250.0) % cyc + cyc) % cyc;
            cfg.setActivePhaseUs(vrr90, ph);
            eng.markConfigDirtyAndSave();
            toast(mc, String.format("Shutter Phase (%s): %.0f us", vrr90 ? "VRR90" : "120Hz", ph));
        }
        while (keyPhaseInc.consumeClick()) {
            double cyc = 2.0e6 / Math.max(30.0, eng.statEmitHz() > 1.0 ? eng.statEmitHz() : 90.0);
            double ph = (cfg.activePhaseUs(vrr90) + 250.0) % cyc;
            cfg.setActivePhaseUs(vrr90, ph);
            eng.markConfigDirtyAndSave();
            toast(mc, String.format("Shutter Phase (%s): %.0f us", vrr90 ? "VRR90" : "120Hz", ph));
        }
        while (keyShutterDec.consumeClick()) {
            double sh = Math.max(250.0, cfg.activeShutterUs(vrr90) - 100.0);
            cfg.setActiveShutterUs(vrr90, sh);
            eng.markConfigDirtyAndSave();
            toast(mc, String.format("Shutter Width (%s): %.0f us", vrr90 ? "VRR90" : "120Hz", sh));
        }
        while (keyShutterInc.consumeClick()) {
            double dispHz = vrr90 ? cfg.vrrSyncHz : eng.detectedDispHz();
            double maxSh = NativeEmitter.maxShutterUs(dispHz, cfg.seqMode, cfg.emitOverrideHz);
            double sh = Math.min(maxSh, cfg.activeShutterUs(vrr90) + 100.0);
            cfg.setActiveShutterUs(vrr90, sh);
            eng.markConfigDirtyAndSave();
            toast(mc, String.format("Shutter Width (%s): %.0f us (max %.0f us)", vrr90 ? "VRR90" : "120Hz", sh, maxSh));
        }
        while (keyXtalkDec.consumeClick()) {
            float xt = Math.max(0.0f, Math.round((cfg.activeXtalk(vrr90) - 0.01f) * 100.0f) / 100.0f);
            cfg.setActiveXtalk(vrr90, xt);
            eng.markConfigDirtyAndSave();
            toast(mc, String.format("Crosstalk Cancel (%s): %.0f%%", vrr90 ? "VRR90" : "120Hz", xt * 100.0f));
        }
        while (keyXtalkInc.consumeClick()) {
            float xt = Math.min(0.18f, Math.round((cfg.activeXtalk(vrr90) + 0.01f) * 100.0f) / 100.0f);
            cfg.setActiveXtalk(vrr90, xt);
            eng.markConfigDirtyAndSave();
            toast(mc, String.format("Crosstalk Cancel (%s): %.0f%%", vrr90 ? "VRR90" : "120Hz", xt * 100.0f));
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
                .then(ClientCommands.literal("depth").executes(ctx -> {
                    StereoEngine eng = StereoEngine.get();
                    eng.config().depthView = !eng.config().depthView;
                    eng.markConfigDirtyAndSave();
                    ctx.getSource().sendFeedback(Component.literal("[NV3D] Per-Eye Depth Buffer Visualizer: "
                            + (eng.config().depthView ? "ON (L/R live depth)" : "OFF")));
                    return 1;
                }))
                .then(ClientCommands.literal("depth-sync").executes(ctx -> {
                    StereoEngine eng = StereoEngine.get();
                    eng.config().depthSync = !eng.config().depthSync;
                    eng.markConfigDirtyAndSave();
                    ctx.getSource().sendFeedback(Component.literal("[NV3D] Per-Eye Hardware Depth Sync: "
                            + (eng.config().depthSync ? "ON" : "OFF")));
                    return 1;
                }))
                .then(ClientCommands.literal("hw-controls").executes(ctx -> {
                    StereoEngine eng = StereoEngine.get();
                    eng.config().hwControls = !eng.config().hwControls;
                    eng.markConfigDirtyAndSave();
                    ctx.getSource().sendFeedback(Component.literal("[NV3D] Physical Pyramid Button/Wheel Poll: "
                            + (eng.config().hwControls ? "ON" : "OFF")));
                    return 1;
                }))
                .then(ClientCommands.literal("vrr")
                        .then(ClientCommands.literal("off").executes(ctx -> {
                            StereoEngine eng = StereoEngine.get();
                            eng.config().vrrSyncHz = 0.0;
                            eng.config().vrrForce = false;
                            eng.markConfigDirtyAndSave();
                            ctx.getSource().sendFeedback(Component.literal("[NV3D] VRR Pacer OFF (running native panel VSync + Dynamic VRR Follower)"));
                            return 1;
                        }))
                        .then(ClientCommands.literal("auto").executes(ctx -> {
                            StereoEngine eng = StereoEngine.get();
                            eng.config().vrrSyncHz = 120.0;
                            eng.config().vrrForce = false;
                            eng.markConfigDirtyAndSave();
                            ctx.getSource().sendFeedback(Component.literal("[NV3D] Sync locked to exact 120.00 Hz (60.00 Hz/eye: native VSync on 120Hz, VRR on >120Hz)"));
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
                                            String.format("[NV3D] VRR Pacer target set to %.2f Hz (%.2f Hz/eye Alt, auto-probing VRR lock)", hz, hz * 0.5)));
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
                                        default                             -> -1;
                                    };
                                    if (cm < 0) {
                                        ctx.getSource().sendError(Component.literal("[NV3D] Use: col1px | col2px | full"));
                                        return 0;
                                    }
                                    StereoEngine eng = StereoEngine.get();
                                    eng.config().colMode = cm;
                                    eng.markConfigDirtyAndSave();
                                    ctx.getSource().sendFeedback(Component.literal("[NV3D] Optical Mode set to " + eng.config().colModeName()));
                                    return 1;
                                })))
                .then(ClientCommands.literal("xtalk")
                        .then(ClientCommands.argument("percent", FloatArgumentType.floatArg(0.0f, 18.0f))
                                .executes(ctx -> {
                                    float pct = FloatArgumentType.getFloat(ctx, "percent");
                                    StereoEngine eng = StereoEngine.get();
                                    boolean vrr90 = eng.isVrrLowRateProfile();
                                    eng.config().setActiveXtalk(vrr90, pct * 0.01f);
                                    eng.markConfigDirtyAndSave();
                                    ctx.getSource().sendFeedback(Component.literal(
                                            String.format("[NV3D] Linear-RGB Crosstalk Cancel (%s) = %.1f%%",
                                                    vrr90 ? "VRR90" : "120Hz", pct)));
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
                            c.phaseUs90 = 14250.0;
                            c.shutterUs90 = 2800.0;
                            c.xtalk90 = 0.00f;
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
                            c.vrrSyncHz = 120.0;
                            c.vrrForce = false;
                            c.seqMode = NativeEmitter.SEQ_ALT;
                            c.emitOverrideHz = 0.0;
                            c.pollSyncHz = 60.0;
                            c.phaseUs = 5000.0;
                            c.shutterUs = 1200.0;
                            c.xtalk = 0.00f;
                            c.targetGameFps = 30.0;
                            eng.markConfigDirtyAndSave();
                            ctx.getSource().sendFeedback(Component.literal(
                                    "[NV3D] Applied exact 120.00 Hz (60.00 Hz/eye) preset: Col-Shut1px, Poll 60Hz (div 2), ph=5000us, sh=1200us, xt=0%, 30.00 FPS"));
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
                            c.targetGameFps = 30.0;
                            eng.markConfigDirtyAndSave();
                            ctx.getSource().sendFeedback(Component.literal(
                                    "[NV3D] Applied G70NC 144Hz zero-flicker preset: Col-Shut1px, 144Hz Alt (72Hz/eye), ph=3800us, sh=2200us, xt=4%, 30.00 FPS"));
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
                            eng.config().pollSyncHz = 60.0;
                            eng.config().emitOverrideHz = 0.0;
                            eng.markConfigDirtyAndSave();
                            ctx.getSource().sendFeedback(Component.literal(
                                    "[NV3D] Decimated USB 0xAA sync polling set to 60.0 Hz (poll_div=2 on 120 Hz -> 60 Hz/eye Z locked)"));
                            return 1;
                        }))
                        .then(ClientCommands.literal("full").executes(ctx -> {
                            StereoEngine eng = StereoEngine.get();
                            eng.config().pollSyncHz = 0.0;
                            eng.config().emitOverrideHz = 0.0;
                            eng.markConfigDirtyAndSave();
                            ctx.getSource().sendFeedback(Component.literal(
                                    "[NV3D] USB 0xAA sync polling set to 1:1 un-decimated (poll_div=1)"));
                            return 1;
                        }))
                        .then(ClientCommands.argument("hz", DoubleArgumentType.doubleArg(30.0, 120.0))
                                .executes(ctx -> {
                                    double hz = DoubleArgumentType.getDouble(ctx, "hz");
                                    StereoEngine eng = StereoEngine.get();
                                    eng.config().pollSyncHz = hz;
                                    eng.config().emitOverrideHz = 0.0;
                                    eng.markConfigDirtyAndSave();
                                    double sw = eng.statEmitHz() > 1.0 ? eng.statEmitHz() : 120.0;
                                    int pdiv = hz < sw - 0.5 ? Math.max(2, Math.min(20, (int) Math.round(sw / hz))) : 1;
                                    ctx.getSource().sendFeedback(Component.literal(
                                            String.format("[NV3D] USB 0xAA sync poll=%.1f Hz (poll_div=%d -> %.2f Hz USB on %.2f Hz / %.2f Hz/eye Z)",
                                                    hz, pdiv, sw / pdiv, sw, sw * 0.5)));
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
                                    boolean vrr90 = eng.isVrrLowRateProfile();
                                    eng.config().setActivePhaseUs(vrr90, v);
                                    eng.markConfigDirtyAndSave();
                                    ctx.getSource().sendFeedback(Component.literal(
                                            String.format("[NV3D] Phase (%s) = %.0f us", vrr90 ? "VRR90" : "120Hz", v)));
                                    return 1;
                                })))
                .then(ClientCommands.literal("shutter")
                        .then(ClientCommands.argument("us", DoubleArgumentType.doubleArg(250.0, 16000.0))
                                .executes(ctx -> {
                                    double v = DoubleArgumentType.getDouble(ctx, "us");
                                    StereoEngine eng = StereoEngine.get();
                                    boolean vrr90 = eng.isVrrLowRateProfile();
                                    eng.config().setActiveShutterUs(vrr90, v);
                                    eng.markConfigDirtyAndSave();
                                    ctx.getSource().sendFeedback(Component.literal(
                                            String.format("[NV3D] Shutter (%s) = %.0f us", vrr90 ? "VRR90" : "120Hz", v)));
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
        boolean vrr90 = eng.isVrrLowRateProfile();
        double ehz = eng.statEmitHz();
        src.sendFeedback(Component.literal(String.format(
                "[NV3D v5.0.1] %s [%s] (%s xt=%.0f%%) | Game %.2f/%.0f FPS | Pres %.2f Hz (max %.1fms) | PLL %.2f Hz | IR %.2f Hz (%.2f/e) Poll %.1fHz (d%d) [%s%s%s] | USB %.1fus (sent %.0f err %.0f rea %.0f jit %.1fus) | DepthSync=%s Sep=%.2f%% IPD=%.3f Conv=%.1f Ph=%.0f Sh=%.0f %s 3DX=%s Hand3D=%s",
                cfg.enabled ? (eng.isDecoupledAttached() ? "DECOUPLED" : "FALLBACK") : "OFF",
                eng.vrrBadge(),
                cfg.colModeName(), cfg.activeXtalk(vrr90) * 100.0f,
                eng.measuredStereoFps(), cfg.targetGameFps,
                eng.measuredPresentHz(), eng.presMaxDtMs(), eng.statDispPllHz(),
                ehz, ehz * 0.5, eng.statUsbPollHz(), eng.statPollDiv(), eng.resolvedSeqLabel(),
                eng.statP1431InSpec() ? "" : " SUB-SPEC<85Hz!",
                eng.statHarmonic() ? "" : " NON-HARM!",
                eng.statUsbUs(), eng.statSent(), eng.statErrs(), eng.statReacquires(), eng.statJitterUs(),
                eng.hasDepthSync() ? "ON" : (cfg.depthSync ? "ARMED" : "OFF"),
                eng.effectiveInfParallaxPct(), cfg.ipdBlocks, cfg.convergenceBlocks,
                cfg.activePhaseUs(vrr90), eng.statEffShutterUs(),
                cfg.swapEyes ? "R/L" : "L/R",
                cfg.crosshair3d ? "ON" : "OFF",
                cfg.handStereo ? "ON" : "OFF"
        )));
    }
}
