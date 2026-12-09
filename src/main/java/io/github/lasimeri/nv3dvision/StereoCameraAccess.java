package io.github.lasimeri.nv3dvision;

import net.minecraft.client.renderer.culling.Frustum;
import net.minecraft.world.phys.Vec3;

/**
 * Mixin duck interface on net.minecraft.client.Camera so Sodium's setupTerrain(Camera)
 * and Iris's cameraPosition uniforms see the exact shifted Left/Right eye coordinates
 * during each eye pass, then restore cleanly before the next tick.
 */
public interface StereoCameraAccess {
    void nv3d$setEyeCamera(Vec3 pos, Frustum frustum);
    void nv3d$restoreCamera();
}
