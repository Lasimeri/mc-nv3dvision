package io.github.lasimeri.nv3dvision.mixin;

import io.github.lasimeri.nv3dvision.StereoEngine;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;

/**
 * NVIDIA GA102/Ampere GPU Timeslice Preemption Slicer (v4.8.0):
 *
 * Measured on RTX 3090 Ti / NVIDIA 620.73.04 Wayland: EGL_CONTEXT_PRIORITY_HIGH_IMG (0x3101)
 * on pres_ctx can only preempt game_ctx between GPFIFO pushbuffer kickoffs. Without periodic
 * glFlush() on game_ctx (since GlSurfaceStereoMixin bypasses GlSurface.present()), both 4K eyes
 * coalesce into a single 30..60 ms unpreemptible submission that starves pres_ctx from 143.99 Hz
 * down to ~67 Hz and injects ~10 odd VBlank flips/sec. Slicing game_ctx with lightweight non-blocking
 * glFlush() after Sodium multi-draws, indirect draws, render passes, and every 8th single draw
 * restores 143.99 Hz rock-solid presentation (0 steps, 0 discards, 5 us jitter).
 */
@Mixin(targets = "com.mojang.renderpearl.backend.opengl.GlCommandEncoder")
public abstract class GlCommandEncoderStereoMixin {
    @Inject(
            method = "executeDraws(Lcom/mojang/renderpearl/backend/opengl/GlRenderPass;Lcom/mojang/renderpearl/api/pipeline/IndexType;Lorg/lwjgl/PointerBuffer;Ljava/nio/IntBuffer;Ljava/nio/IntBuffer;I)V",
            at = @At("RETURN")
    )
    private void nv3d$flushAfterMultiDraw(CallbackInfo ci) {
        StereoEngine.get().onGameMultiDrawFlush();
    }

    @Inject(
            method = "executeDrawIndirect(Lcom/mojang/renderpearl/backend/opengl/GlRenderPass;Lcom/mojang/renderpearl/api/pipeline/IndexType;Lcom/mojang/renderpearl/backend/opengl/GlBuffer;JI)V",
            at = @At("RETURN")
    )
    private void nv3d$flushAfterDrawIndirect(CallbackInfo ci) {
        StereoEngine.get().onGameMultiDrawFlush();
    }

    @Inject(
            method = "executeDraw(Lcom/mojang/renderpearl/backend/opengl/GlRenderPass;IIILcom/mojang/renderpearl/api/pipeline/IndexType;II)V",
            at = @At("RETURN")
    )
    private void nv3d$flushPeriodicDraw(CallbackInfo ci) {
        StereoEngine.get().onGameDrawFlushTick();
    }

    @Inject(
            method = "submitRenderPass()V",
            at = @At("RETURN")
    )
    private void nv3d$flushAfterRenderPass(CallbackInfo ci) {
        StereoEngine.get().onGameMultiDrawFlush();
    }
}
