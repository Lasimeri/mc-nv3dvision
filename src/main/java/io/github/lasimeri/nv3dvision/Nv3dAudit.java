package io.github.lasimeri.nv3dvision;

import java.lang.reflect.Method;
import java.nio.file.Path;
import net.fabricmc.loader.api.FabricLoader;
import net.fabricmc.loader.api.entrypoint.PreLaunchEntrypoint;

/**
 * Self-checking preLaunch audit gate (-Dnv3dvision.audit=true) for v5.0.0:
 *   - Core (15 handlers): Minecraft (5), GlSurface (3), Camera (3), GameRenderer (1), Hud (3)
 *   - Optional Iris per-eye depth/temporal sync (5 handlers when Iris is present):
 *     CameraPositionTracker (2), MatrixUniforms$Previous (2), HandRenderer (1)
 */
public final class Nv3dAudit implements PreLaunchEntrypoint {
    private static final String[] TARGETS = {
        "net.minecraft.client.Minecraft",
        "com.mojang.renderpearl.backend.opengl.GlSurface",
        "net.minecraft.client.Camera",
        "net.minecraft.client.renderer.GameRenderer",
        "net.minecraft.client.gui.Hud"
    };
    private static final int[] WANT_HANDLERS = { 5, 3, 3, 1, 3 };

    private static final String[] IRIS_TARGETS = {
        "net.irisshaders.iris.uniforms.CameraUniforms$CameraPositionTracker",
        "net.irisshaders.iris.uniforms.MatrixUniforms$Previous",
        "net.irisshaders.iris.pathways.HandRenderer"
    };
    private static final int[] IRIS_WANT = { 2, 2, 1 };

    @Override
    public void onPreLaunch() {
        if (!Boolean.getBoolean("nv3dvision.audit")) {
            return;
        }
        boolean pass = auditGroup(TARGETS, WANT_HANDLERS);
        if (FabricLoader.getInstance().isModLoaded("iris")) {
            pass &= auditGroup(IRIS_TARGETS, IRIS_WANT);
        }

        Path cfgDir = FabricLoader.getInstance().getConfigDir();
        boolean nativeOk = NativeEmitter.ensureLoaded(cfgDir);
        System.out.println("NV3DVISION AUDIT NATIVE: loaded=" + nativeOk + " monoNs=" + NativeEmitter.monoNs());
        pass &= nativeOk;
        System.out.println("NV3DVISION AUDIT VERDICT: " + (pass ? "PASS" : "FAIL"));
        System.exit(pass ? 0 : 1);
    }

    private static boolean auditGroup(String[] classes, int[] wants) {
        boolean ok = true;
        for (int i = 0; i < classes.length; i++) {
            try {
                Class<?> cls = Class.forName(classes[i], false, Nv3dAudit.class.getClassLoader());
                int landed = 0;
                for (Method m : cls.getDeclaredMethods()) {
                    if (m.getName().contains("nv3d$")) {
                        landed++;
                    }
                }
                System.out.println("NV3DVISION AUDIT " + classes[i] + ": handlers=" + landed + " want=" + wants[i]);
                if (landed != wants[i]) {
                    ok = false;
                }
            } catch (Throwable t) {
                System.out.println("NV3DVISION AUDIT " + classes[i] + ": FAILED: " + t);
                t.printStackTrace(System.out);
                ok = false;
            }
        }
        return ok;
    }
}
