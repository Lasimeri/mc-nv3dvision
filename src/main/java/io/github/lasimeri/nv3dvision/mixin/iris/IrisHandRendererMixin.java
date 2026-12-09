package io.github.lasimeri.nv3dvision.mixin.iris;

import com.mojang.blaze3d.vertex.PoseStack;
import io.github.lasimeri.nv3dvision.StereoEngine;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.Pseudo;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfoReturnable;

/**
 * Applies NVISION08 per-eye stereo depth transform to Iris HandRenderer.setupGlState so both
 * solid and translucent first-person hands write stereo-synced depth into depthtex0 when Iris
 * replaces vanilla GameRenderer.renderItemInHand.
 */
@Pseudo
@Mixin(targets = "net.irisshaders.iris.pathways.HandRenderer", remap = false)
public abstract class IrisHandRendererMixin {
    @Inject(
            method = "setupGlState(Lnet/minecraft/client/renderer/GameRenderer;Lnet/minecraft/client/renderer/state/level/CameraRenderState;Lorg/joml/Matrix4fc;F)Lcom/mojang/blaze3d/vertex/PoseStack;",
            at = @At("RETURN"),
            remap = false
    )
    private void nv3d$applyIrisHandStereo(CallbackInfoReturnable<PoseStack> cir) {
        StereoEngine eng = StereoEngine.get();
        if (eng.shouldApplyHandStereo()) {
            eng.applyHandStereoMatrix(cir.getReturnValue());
        }
    }
}
