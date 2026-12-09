package io.github.lasimeri.nv3dvision.mixin.iris;

import io.github.lasimeri.nv3dvision.StereoEngine;
import org.joml.Matrix4f;
import org.joml.Matrix4fc;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.Pseudo;
import org.spongepowered.asm.mixin.Shadow;
import org.spongepowered.asm.mixin.Unique;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfoReturnable;

/**
 * Isolates Iris MatrixUniforms$Previous (gbufferPreviousProjection, gbufferPreviousModelView)
 * per stereo eye so depth-buffer reprojection never receives the opposite eye's sheared m20 matrix.
 */
@Pseudo
@Mixin(targets = "net.irisshaders.iris.uniforms.MatrixUniforms$Previous", remap = false)
public abstract class IrisMatrixPreviousMixin {
    @Shadow(remap = false)
    private Matrix4f previous;

    @Unique
    private final Matrix4f[] nv3d$eyePrev = new Matrix4f[2];

    @Unique
    private boolean nv3d$firstEyeMatrix = false;

    @Inject(method = "get()Lorg/joml/Matrix4fc;", at = @At("HEAD"), remap = false)
    private void nv3d$loadEyePreviousMatrix(CallbackInfoReturnable<Matrix4fc> cir) {
        StereoEngine eng = StereoEngine.get();
        if (!eng.isRenderingStereoEye() || !eng.config().depthSync) {
            this.nv3d$firstEyeMatrix = false;
            return;
        }
        int eye = eng.activeEyeIndex();
        if (this.nv3d$eyePrev[eye] != null) {
            this.previous = this.nv3d$eyePrev[eye];
            this.nv3d$firstEyeMatrix = false;
        } else {
            this.nv3d$firstEyeMatrix = true;
        }
    }

    @Inject(method = "get()Lorg/joml/Matrix4fc;", at = @At("RETURN"), cancellable = true, remap = false)
    private void nv3d$storeEyePreviousMatrix(CallbackInfoReturnable<Matrix4fc> cir) {
        StereoEngine eng = StereoEngine.get();
        if (!eng.isRenderingStereoEye() || !eng.config().depthSync) {
            return;
        }
        int eye = eng.activeEyeIndex();
        Matrix4f cur = new Matrix4f(this.previous);
        this.nv3d$eyePrev[eye] = cur;
        if (this.nv3d$firstEyeMatrix) {
            this.nv3d$firstEyeMatrix = false;
            cir.setReturnValue(new Matrix4f(cur));
        }
    }
}
