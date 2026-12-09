package io.github.lasimeri.nv3dvision.mixin;

import com.llamalad7.mixinextras.injector.wrapoperation.Operation;
import com.llamalad7.mixinextras.injector.wrapoperation.WrapOperation;
import io.github.lasimeri.nv3dvision.StereoEngine;
import net.minecraft.client.DeltaTracker;
import net.minecraft.client.Minecraft;
import net.minecraft.client.renderer.GameRenderer;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;

/**
 * Decoupled 30.00 FPS stereo-pair producer hooks on Minecraft.renderFrame(boolean).
 * The 120/144/165 Hz swapchain presentation and USB IR sync run on independent native C threads;
 * Minecraft's Render thread strictly renders L & R eyes offscreen, publishes GL handles + fence,
 * and paces itself to exact 30.00 FPS.
 */
@Mixin(Minecraft.class)
public abstract class MinecraftStereoMixin {
    @Inject(method = "renderFrame(Z)V", at = @At("HEAD"))
    private void nv3d$beginFrame(boolean renderLevel, CallbackInfo ci) {
        StereoEngine.get().beginDisplayFrame((Minecraft) (Object) this, renderLevel);
    }

    @WrapOperation(
            method = "renderFrame(Z)V",
            at = @At(
                    value = "INVOKE",
                    target = "Lnet/minecraft/client/DeltaTracker$Timer;advanceRealTime(J)V"
            )
    )
    private void nv3d$freezeDeltaOnRightEye(
            DeltaTracker.Timer timer, long nowMs, Operation<Void> original) {
        if (StereoEngine.get().currentSlotAction() == StereoEngine.SLOT_RENDER_RIGHT) {
            return;
        }
        original.call(timer, nowMs);
    }

    @WrapOperation(
            method = "renderFrame(Z)V",
            at = @At(
                    value = "INVOKE",
                    target = "Lnet/minecraft/client/renderer/GameRenderer;render()V"
            )
    )
    private void nv3d$renderAndPublishEye(GameRenderer gr, Operation<Void> original) {
        try {
            original.call(gr);
        } finally {
            StereoEngine.get().restoreCameraAfterEye(gr.mainCamera());
        }
        StereoEngine eng = StereoEngine.get();
        if (eng.isActive()) {
            eng.captureAndPublishEye(gr.mainRenderTarget());
        }
    }

    @WrapOperation(
            method = "renderFrame(Z)V",
            at = @At(
                    value = "INVOKE",
                    target = "Lnet/minecraft/client/FramerateLimiter;limitDisplayFPS(I)V"
            )
    )
    private void nv3d$bypassVanillaFpsCapWhenActive(int fpsLimit, Operation<Void> original) {
        if (StereoEngine.get().isActive()) {
            return;
        }
        original.call(fpsLimit);
    }

    @Inject(method = "renderFrame(Z)V", at = @At("RETURN"))
    private void nv3d$paceGameThread30Fps(boolean renderLevel, CallbackInfo ci) {
        StereoEngine.get().endDisplayFrame();
    }
}
