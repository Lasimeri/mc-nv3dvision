package io.github.lasimeri.nv3dvision;

import java.lang.reflect.Method;
import java.nio.file.Path;
import net.fabricmc.loader.api.FabricLoader;
import net.fabricmc.loader.api.entrypoint.PreLaunchEntrypoint;

/**
 * Self-checking preLaunch audit gate (-Dnv3dvision.audit=true) for v4.1.0:
 *   - Minecraft: 5 handlers (HEAD, RETURN, 3 @WrapOperation)
 *   - GlSurface: 3 handlers (configure, blitFromTexture, present bypass when decoupled)
 *   - Camera: 1 handler (extractRenderState RETURN)
 *   - GameRenderer: 1 handler (NVISION08 first-person hand stereo @WrapOperation)
 *   - Hud: 3 handlers (extractCrosshair HEAD/RETURN + extractRenderState TAIL)
 */
public final class Nv3dAudit implements PreLaunchEntrypoint {
    private static final String[] TARGETS = {
        "net.minecraft.client.Minecraft",
        "com.mojang.renderpearl.backend.opengl.GlSurface",
        "com.mojang.renderpearl.backend.opengl.GlCommandEncoder",
        "net.minecraft.client.Camera",
        "net.minecraft.client.renderer.GameRenderer",
        "net.minecraft.client.gui.Hud"
    };
    private static final int[] WANT_HANDLERS = { 5, 3, 4, 3, 1, 3 };

    @Override
    public void onPreLaunch() {
        if (!Boolean.getBoolean("nv3dvision.audit")) {
            return;
        }
        boolean pass = true;
        for (int i = 0; i < TARGETS.length; i++) {
            try {
                Class<?> cls = Class.forName(TARGETS[i], false, Nv3dAudit.class.getClassLoader());
                int landed = 0;
                for (Method m : cls.getDeclaredMethods()) {
                    if (m.getName().contains("nv3d$")) {
                        landed++;
                    }
                }
                System.out.println("NV3DVISION AUDIT " + TARGETS[i] + ": handlers=" + landed + " want=" + WANT_HANDLERS[i]);
                if (landed != WANT_HANDLERS[i]) {
                    pass = false;
                }
            } catch (Throwable t) {
                System.out.println("NV3DVISION AUDIT " + TARGETS[i] + ": FAILED: " + t);
                t.printStackTrace(System.out);
                pass = false;
            }
        }

        Path cfgDir = FabricLoader.getInstance().getConfigDir();
        boolean nativeOk = NativeEmitter.ensureLoaded(cfgDir);
        System.out.println("NV3DVISION AUDIT NATIVE: loaded=" + nativeOk + " monoNs=" + NativeEmitter.monoNs());
        pass &= nativeOk;
        System.out.println("NV3DVISION AUDIT VERDICT: " + (pass ? "PASS" : "FAIL"));
        System.exit(pass ? 0 : 1);
    }
}
