package io.github.lasimeri.nv3dvision.mixin.iris;

import io.github.lasimeri.nv3dvision.StereoEngine;
import org.joml.Vector3d;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.Pseudo;
import org.spongepowered.asm.mixin.Shadow;
import org.spongepowered.asm.mixin.Unique;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;

/**
 * Isolates Iris CameraPositionTracker per stereo eye (Left vs Right) so previousCameraPosition
 * and previousCameraPositionUnshifted NEVER cross-contaminate across eyes during shader depth
 * reprojection (TAA, SSR, SSAO, volumetric clouds, water depth, shadows).
 */
@Pseudo
@Mixin(targets = "net.irisshaders.iris.uniforms.CameraUniforms$CameraPositionTracker", remap = false)
public abstract class IrisCameraTrackerMixin {
    @Shadow(remap = false)
    private Vector3d previousCameraPosition;

    @Shadow(remap = false)
    private Vector3d currentCameraPosition;

    @Shadow(remap = false)
    private Vector3d previousCameraPositionUnshifted;

    @Shadow(remap = false)
    private Vector3d currentCameraPositionUnshifted;

    @Unique
    private final Vector3d[] nv3d$eyeCur = new Vector3d[2];

    @Unique
    private final Vector3d[] nv3d$eyeCurUnshifted = new Vector3d[2];

    @Unique
    private boolean nv3d$firstEyeFrame = false;

    @Inject(method = "update()V", at = @At("HEAD"), remap = false)
    private void nv3d$restoreEyeCameraHistory(CallbackInfo ci) {
        StereoEngine eng = StereoEngine.get();
        if (!eng.isRenderingStereoEye() || !eng.config().depthSync) {
            this.nv3d$firstEyeFrame = false;
            return;
        }
        int eye = eng.activeEyeIndex();
        if (this.nv3d$eyeCur[eye] != null) {
            this.currentCameraPosition = this.nv3d$eyeCur[eye];
            this.currentCameraPositionUnshifted = this.nv3d$eyeCurUnshifted[eye];
            this.nv3d$firstEyeFrame = false;
        } else {
            this.nv3d$firstEyeFrame = true;
        }
    }

    @Inject(method = "update()V", at = @At("RETURN"), remap = false)
    private void nv3d$saveEyeCameraHistory(CallbackInfo ci) {
        StereoEngine eng = StereoEngine.get();
        if (!eng.isRenderingStereoEye() || !eng.config().depthSync) {
            return;
        }
        int eye = eng.activeEyeIndex();
        if (this.nv3d$firstEyeFrame) {
            this.previousCameraPosition = new Vector3d(this.currentCameraPosition);
            this.previousCameraPositionUnshifted = new Vector3d(this.currentCameraPositionUnshifted);
            this.nv3d$firstEyeFrame = false;
        }
        this.nv3d$eyeCur[eye] = new Vector3d(this.currentCameraPosition);
        this.nv3d$eyeCurUnshifted[eye] = new Vector3d(this.currentCameraPositionUnshifted);
    }
}
