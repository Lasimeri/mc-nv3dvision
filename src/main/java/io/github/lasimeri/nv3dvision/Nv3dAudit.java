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
            pass &= auditIrisMatrixPreviousRuntime();
        }

        Path cfgDir = FabricLoader.getInstance().getConfigDir();
        boolean nativeOk = NativeEmitter.ensureLoaded(cfgDir);
        System.out.println("NV3DVISION AUDIT NATIVE: loaded=" + nativeOk + " monoNs=" + NativeEmitter.monoNs());
        pass &= nativeOk;
        System.out.println("NV3DVISION AUDIT VERDICT: " + (pass ? "PASS" : "FAIL"));
        System.exit(pass ? 0 : 1);
    }

    private static boolean auditIrisMatrixPreviousRuntime() {
        try {
            Class<?> prevCls = Class.forName(
                    "net.irisshaders.iris.uniforms.MatrixUniforms$Previous",
                    true, Nv3dAudit.class.getClassLoader());
            var ctor = prevCls.getDeclaredConstructor(java.util.function.Supplier.class);
            ctor.setAccessible(true);
            var getM = prevCls.getDeclaredMethod("get");
            getM.setAccessible(true);

            org.joml.Matrix4f mL1 = new org.joml.Matrix4f().m20(-0.04f);
            org.joml.Matrix4f mR1 = new org.joml.Matrix4f().m20(+0.04f);
            org.joml.Matrix4f mL2 = new org.joml.Matrix4f().m20(-0.08f);
            org.joml.Matrix4f mR2 = new org.joml.Matrix4f().m20(+0.08f);
            org.joml.Matrix4f[] cur = { mL1 };
            java.util.function.Supplier<org.joml.Matrix4fc> sup = () -> cur[0];
            Object inst = ctor.newInstance(sup);

            var slotField = StereoEngine.class.getDeclaredField("currentSlotAction");
            slotField.setAccessible(true);
            StereoEngine eng = StereoEngine.get();
            eng.config().depthSync = true;

            /* Frame 1 Left -> first eye call triggers cir.setReturnValue(cur) */
            slotField.setInt(eng, StereoEngine.SLOT_RENDER_LEFT);
            cur[0] = mL1;
            org.joml.Matrix4fc rL1 = (org.joml.Matrix4fc) getM.invoke(inst);
            /* Frame 1 Right -> first eye call triggers cir.setReturnValue(cur) */
            slotField.setInt(eng, StereoEngine.SLOT_RENDER_RIGHT);
            cur[0] = mR1;
            org.joml.Matrix4fc rR1 = (org.joml.Matrix4fc) getM.invoke(inst);
            /* Frame 2 Left -> MUST return mL1 (-0.04), NEVER mR1 (+0.04)! */
            slotField.setInt(eng, StereoEngine.SLOT_RENDER_LEFT);
            cur[0] = mL2;
            org.joml.Matrix4fc rL2 = (org.joml.Matrix4fc) getM.invoke(inst);
            /* Frame 2 Right -> MUST return mR1 (+0.04), NEVER mL2 (-0.08)! */
            slotField.setInt(eng, StereoEngine.SLOT_RENDER_RIGHT);
            cur[0] = mR2;
            org.joml.Matrix4fc rR2 = (org.joml.Matrix4fc) getM.invoke(inst);
            slotField.setInt(eng, StereoEngine.SLOT_PASSTHROUGH);

            boolean ok = Math.abs(rL1.m20() - (-0.04f)) < 1e-5f
                    && Math.abs(rR1.m20() - (+0.04f)) < 1e-5f
                    && Math.abs(rL2.m20() - (-0.04f)) < 1e-5f
                    && Math.abs(rR2.m20() - (+0.04f)) < 1e-5f;
            System.out.println(String.format(
                    "NV3DVISION AUDIT IRIS_PREV_RUNTIME: L1=%.3f R1=%.3f L2=%.3f R2=%.3f ok=%s",
                    rL1.m20(), rR1.m20(), rL2.m20(), rR2.m20(), ok));
            return ok;
        } catch (Throwable t) {
            System.out.println("NV3DVISION AUDIT IRIS_PREV_RUNTIME: FAILED: " + t);
            t.printStackTrace(System.out);
            return false;
        }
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
