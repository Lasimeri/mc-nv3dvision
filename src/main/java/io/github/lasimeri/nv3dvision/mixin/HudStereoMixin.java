package io.github.lasimeri.nv3dvision.mixin;

import io.github.lasimeri.nv3dvision.NativeEmitter;
import io.github.lasimeri.nv3dvision.StereoConfig;
import io.github.lasimeri.nv3dvision.StereoEngine;
import net.minecraft.client.DeltaTracker;
import net.minecraft.client.Minecraft;
import net.minecraft.client.gui.GuiGraphicsExtractor;
import net.minecraft.client.gui.Hud;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.Unique;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;

/**
 * 1. NVIDIA 3D Vision Developer Guide (BPG-05394-001_v04) Laser-Sight 3D Crosshair.
 * 2. Live decoupled 3-thread VRR + Col-Shut1px telemetry strip.
 */
@Mixin(Hud.class)
public abstract class HudStereoMixin {
    @Unique
    private boolean nv3d$crosshairPushed = false;

    @Inject(
            method = "extractCrosshair(Lnet/minecraft/client/gui/GuiGraphicsExtractor;Lnet/minecraft/client/DeltaTracker;)V",
            at = @At("HEAD")
    )
    private void nv3d$pushCrosshairDepth(
            GuiGraphicsExtractor gfx, DeltaTracker deltaTracker, CallbackInfo ci) {
        float dx = StereoEngine.get().computeCrosshairStereoShiftPx(gfx.guiWidth());
        if (dx != 0.0f) {
            gfx.pose().pushMatrix();
            gfx.pose().translate(dx, 0.0f);
            this.nv3d$crosshairPushed = true;
        } else {
            this.nv3d$crosshairPushed = false;
        }
    }

    @Inject(
            method = "extractCrosshair(Lnet/minecraft/client/gui/GuiGraphicsExtractor;Lnet/minecraft/client/DeltaTracker;)V",
            at = @At("RETURN")
    )
    private void nv3d$popCrosshairDepth(
            GuiGraphicsExtractor gfx, DeltaTracker deltaTracker, CallbackInfo ci) {
        if (this.nv3d$crosshairPushed) {
            this.nv3d$crosshairPushed = false;
            gfx.pose().popMatrix();
        }
    }

    @Inject(
            method = "extractRenderState(Lnet/minecraft/client/gui/GuiGraphicsExtractor;Lnet/minecraft/client/DeltaTracker;)V",
            at = @At("TAIL")
    )
    private void nv3d$drawTelemetryHud(
            GuiGraphicsExtractor gfx, DeltaTracker deltaTracker, CallbackInfo ci) {
        StereoEngine eng = StereoEngine.get();
        StereoConfig cfg = eng.config();
        if (!cfg.enabled || !cfg.hudOverlay) return;

        Minecraft mc = Minecraft.getInstance();
        if (mc == null || mc.font == null) return;

        double emitHz = eng.statEmitHz();
        String flags = " [" + eng.vrrBadge() + "]";
        if (!eng.isDecoupledAttached()) flags += " [FALLBACK]";
        else if (!eng.statFeedbackOk()) flags += " [!NO-DISPLAY-FEEDBACK]";
        if (!eng.hasEmitter()) flags += " [NO-USB]";
        else {
            if (!eng.statP1431InSpec()) flags += " [!SUB-SPEC<85Hz]";
            if (!eng.statHarmonic()) flags += " [!NON-HARM]";
        }

        String rBadge = cfg.renderMode == NativeEmitter.RENDER_DUAL ? "Dual"
                : (cfg.renderMode == NativeEmitter.RENDER_DIBR_DAV2
                ? (eng.statDav2Ready() ? String.format("DIBR-DAv2 %.1fms", eng.statDav2Ms()) : "DIBR-Z(fb)")
                : "DIBR-Z");
        String line1 = String.format(
                "NV3D v4.8.0 | %s | %s xt=%.0f%% | Game %.1f/%.0f FPS | Pres %.1f Hz (max %.1fms) | IR %.1f Hz (%.1f/e) [%s]%s",
                rBadge, cfg.colModeName(), cfg.xtalk * 100.0f,
                eng.measuredStereoFps(), cfg.targetGameFps,
                eng.measuredPresentHz(), eng.presMaxDtMs(),
                emitHz, emitHz * 0.5, eng.resolvedSeqLabel(), flags
        );
        double ovlpUs = eng.shutterOverlapUs();
        String ovlpWarn = ovlpUs > 50.0 ? String.format(" [!OVLP +%.1fms]", ovlpUs * 1e-3) : "";
        String line2 = String.format(
                "PLL %.2fHz jit %.1fus usb %.0fus err %.0f rea %.0f glErr %.0f | Sep %.1f%% IPD %.2f Conv %.1f | Ph %.0f Sh %.0f%s | %s%s%s%s",
                eng.statDispPllHz(), eng.statJitterUs(), eng.statUsbUs(), eng.statErrs(), eng.statReacquires(), eng.presGlErrs(),
                eng.effectiveInfParallaxPct(), cfg.ipdBlocks, cfg.convergenceBlocks,
                cfg.phaseUs, eng.statEffShutterUs() > 1.0 ? eng.statEffShutterUs() : cfg.shutterUs,
                ovlpWarn,
                cfg.swapEyes ? "R/L" : "L/R",
                cfg.crosshair3d ? " 3DX" : "",
                cfg.handStereo ? " H3D" : "",
                cfg.calCard ? " [CAL-CARD]" : ""
        );

        String line3 = String.format(
                "Display %.3f Hz (measured) | jitter %.0f us | commit->display %.1f ms | timeline steps %.0f | discarded %.0f",
                eng.statDisplayHz(), eng.statDisplayJitterUs(), eng.statDisplayLatencyMs(),
                eng.statDisplaySteps(), eng.statDiscarded());

        boolean cpOn = eng.isColorProbeEnabled();
        String line4 = null;
        int w = Math.max(Math.max(mc.font.width(line1), mc.font.width(line2)), mc.font.width(line3)) + 8;
        if (cpOn) {
            double[] cp = eng.colorProbeStats();
            line4 = String.format(
                    "GPU-RGB (n=%.0f) L=(%.0f,%.0f,%.0f gex=%+.1f) R=(%.0f,%.0f,%.0f gex=%+.1f) | max|L-R|_G=%.1f max_dGex=%.1f",
                    cp[1], cp[2], cp[3], cp[4], cp[8], cp[5], cp[6], cp[7], cp[9], cp[11], cp[10]);
            w = Math.max(w, mc.font.width(line4) + 8);
        }
        gfx.fill(4, 4, 4 + w, cpOn ? 48 : 38, 0xA0080C12);
        int col1 = !eng.isDecoupledAttached() ? 0xFFFF6666
                : (eng.hasEmitter() && eng.statP1431InSpec() && eng.statHarmonic() ? 0xFF55FF99 : 0xFFFFCC44);
        gfx.text(mc.font, line1, 8, 7, col1, true);
        gfx.text(mc.font, line2, 8, 17, ovlpUs > 50.0 ? 0xFFFF8844 : 0xFFD0E4FF, true);
        gfx.text(mc.font, line3, 8, 27, eng.statFeedbackOk() ? 0xFFB8F0C8 : 0xFFFF6666, true);
        if (line4 != null) {
            gfx.text(mc.font, line4, 8, 37, 0xFFFFE088, true);
        }
    }
}
