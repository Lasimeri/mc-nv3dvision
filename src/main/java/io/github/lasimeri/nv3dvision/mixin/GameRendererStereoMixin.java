package io.github.lasimeri.nv3dvision.mixin;

import com.llamalad7.mixinextras.injector.wrapoperation.Operation;
import com.llamalad7.mixinextras.injector.wrapoperation.WrapOperation;
import com.mojang.blaze3d.vertex.PoseStack;
import io.github.lasimeri.nv3dvision.StereoEngine;
import net.minecraft.client.renderer.FirstPersonHandsAndItemsRenderer;
import net.minecraft.client.renderer.GameRenderer;
import net.minecraft.client.renderer.SubmitNodeCollector;
import net.minecraft.client.renderer.state.level.FirstPersonHandsAndItemsRenderState;
import net.minecraft.client.renderer.state.level.PlayerRenderState;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;

/**
 * NVIDIA 3D Vision Developer Guide (NVISION08 + BPG-05394-001_v04) First-Person Hand Stereo:
 * Applies an eye-space asymmetric off-axis stereo shear-translate on PoseStack around
 * FirstPersonHandsAndItemsRenderer.submitHandsWithItems so held items have natural volumetric
 * 3D depth extending IN-SCREEN without clipping out of the bottom-right screen edge.
 */
@Mixin(GameRenderer.class)
public abstract class GameRendererStereoMixin {
    @WrapOperation(
            method = "renderItemInHand(Lnet/minecraft/client/renderer/state/level/CameraRenderState;Lnet/minecraft/client/renderer/state/level/PlayerRenderState;Lcom/mojang/renderpearl/api/textures/GpuTextureView;)V",
            at = @At(
                    value = "INVOKE",
                    target = "Lnet/minecraft/client/renderer/FirstPersonHandsAndItemsRenderer;submitHandsWithItems(FLcom/mojang/blaze3d/vertex/PoseStack;Lnet/minecraft/client/renderer/SubmitNodeCollector;Lnet/minecraft/client/renderer/state/level/PlayerRenderState;Lnet/minecraft/client/renderer/state/level/FirstPersonHandsAndItemsRenderState;)V"
            )
    )
    private void nv3d$stereoFirstPersonHand(
            FirstPersonHandsAndItemsRenderer instance,
            float partialTicks,
            PoseStack poseStack,
            SubmitNodeCollector collector,
            PlayerRenderState playerState,
            FirstPersonHandsAndItemsRenderState handsState,
            Operation<Void> original) {
        StereoEngine eng = StereoEngine.get();
        if (!eng.shouldApplyHandStereo()) {
            original.call(instance, partialTicks, poseStack, collector, playerState, handsState);
            return;
        }
        poseStack.pushPose();
        eng.applyHandStereoMatrix(poseStack);
        try {
            original.call(instance, partialTicks, poseStack, collector, playerState, handsState);
        } finally {
            poseStack.popPose();
        }
    }
}
