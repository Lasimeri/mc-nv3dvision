package io.github.lasimeri.nv3dvision.mixin;

import com.mojang.renderpearl.api.device.GpuSurface;
import com.mojang.renderpearl.api.textures.GpuTextureView;
import com.mojang.renderpearl.backend.api.CommandEncoderBackend;
import com.mojang.renderpearl.backend.opengl.GlSurface;
import io.github.lasimeri.nv3dvision.StereoEngine;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.Shadow;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;

/**
 * Cleanly bypasses GlSurface's FBO-0 blit, SDL_GL_SwapWindow, and makeCurrent/SetSwapInterval
 * whenever our dedicated pure-C EGL 120/144/165 Hz Present Thread owns the window EGLSurface.
 * Leaves FrontendGpuSurface's acquire/blit/present state machine 100% vanilla-clean.
 */
@Mixin(GlSurface.class)
public abstract class GlSurfaceStereoMixin {
    @Shadow
    private int swapchainWidth;

    @Shadow
    private int swapchainHeight;

    @Inject(
            method = "configure(Lcom/mojang/renderpearl/api/device/GpuSurface$Configuration;)V",
            at = @At("HEAD"),
            cancellable = true
    )
    private void nv3d$skipConfigureWhenDecoupled(GpuSurface.Configuration cfg, CallbackInfo ci) {
        if (StereoEngine.get().isDecoupledAttached()) {
            this.swapchainWidth = cfg.width();
            this.swapchainHeight = cfg.height();
            ci.cancel();
        }
    }

    @Inject(
            method = "blitFromTexture(Lcom/mojang/renderpearl/backend/api/CommandEncoderBackend;Lcom/mojang/renderpearl/api/textures/GpuTextureView;)V",
            at = @At("HEAD"),
            cancellable = true
    )
    private void nv3d$skipBlitWhenDecoupled(
            CommandEncoderBackend encoder, GpuTextureView view, CallbackInfo ci) {
        if (StereoEngine.get().isDecoupledAttached()) {
            ci.cancel();
        }
    }

    @Inject(
            method = "present()V",
            at = @At("HEAD"),
            cancellable = true
    )
    private void nv3d$skipPresentWhenDecoupled(CallbackInfo ci) {
        if (StereoEngine.get().isDecoupledAttached()) {
            ci.cancel();
        }
    }
}
