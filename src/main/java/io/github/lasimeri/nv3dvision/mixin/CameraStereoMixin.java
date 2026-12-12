package io.github.lasimeri.nv3dvision.mixin;

import io.github.lasimeri.nv3dvision.StereoCameraAccess;
import io.github.lasimeri.nv3dvision.StereoEngine;
import net.minecraft.client.Camera;
import net.minecraft.client.DeltaTracker;
import net.minecraft.client.renderer.culling.Frustum;
import net.minecraft.client.renderer.state.level.CameraRenderState;
import net.minecraft.core.BlockPos;
import net.minecraft.world.phys.Vec3;
import org.spongepowered.asm.mixin.Final;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.Shadow;
import org.spongepowered.asm.mixin.Unique;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;

/**
 * Applies exact horizontal eye translation (+/- IPD/2 along world leftVector),
 * frozen Left->Right cyclopean snapshot replay, and reversed-Z-invariant asymmetric
 * off-axis frustum shear (m20) to BOTH CameraRenderState AND Camera's live fields
 * (so Sodium setupTerrain and Iris shader uniforms see the exact stereo eye position).
 */
@Mixin(Camera.class)
public abstract class CameraStereoMixin implements StereoCameraAccess {
    @Shadow
    private Vec3 position;

    @Shadow
    @Final
    private BlockPos.MutableBlockPos blockPosition;

    @Shadow
    private Frustum cullFrustum;

    @Unique
    private Vec3 nv3d$savedPos = null;

    @Unique
    private Frustum nv3d$savedFrustum = null;

    @Inject(
            method = "extractRenderState(Lnet/minecraft/client/renderer/state/level/CameraRenderState;Lnet/minecraft/client/DeltaTracker;)V",
            at = @At("RETURN")
    )
    private void nv3d$applyStereoCamera(
            CameraRenderState state, DeltaTracker deltaTracker, CallbackInfo ci) {
        StereoEngine eng = StereoEngine.get();
        if (eng.isRenderingStereoEye() || eng.currentSlotAction() == StereoEngine.SLOT_RENDER_DIBR) {
            eng.applyCameraStereo((Camera) (Object) this, state);
        }
    }

    @Override
    public void nv3d$setEyeCamera(Vec3 pos, Frustum frustum) {
        if (this.nv3d$savedPos == null) {
            this.nv3d$savedPos = this.position;
            this.nv3d$savedFrustum = this.cullFrustum;
        }
        this.position = pos;
        this.blockPosition.set(pos.x, pos.y, pos.z);
        if (frustum != null) {
            this.cullFrustum = frustum;
        }
    }

    @Override
    public void nv3d$restoreCamera() {
        if (this.nv3d$savedPos != null) {
            this.position = this.nv3d$savedPos;
            this.blockPosition.set(this.nv3d$savedPos.x, this.nv3d$savedPos.y, this.nv3d$savedPos.z);
            this.cullFrustum = this.nv3d$savedFrustum;
            this.nv3d$savedPos = null;
            this.nv3d$savedFrustum = null;
        }
    }
}
