package io.github.lasimeri.nv3dvision;

import java.io.IOException;
import java.io.InputStream;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Arrays;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;

/**
 * Zero-allocation JNI bridge to libnv3d_mc.so (v4.8.0):
 *   - Decoupled pure-C VRR-wired EGL Col-Shut1px / Col-Shut2px / Full-Shut GLSL 330 Presenter
 *   - Native C FX2LP USB IR Pacer Thread (0955:7003 -> 0955:0007, Dynamic VRR Follower + Z crystal trim)
 */
public final class NativeEmitter {
    private static final Logger LOG = LoggerFactory.getLogger("nv3dvision");
    private static final String RES_SO = "/assets/nv3dvision/native/libnv3d_mc.so";
    private static final String RES_FW = "/assets/nv3dvision/native/nvstusb.fw";

    public static final int SEQ_HOLD2 = 0;
    public static final int SEQ_BFI   = 1;
    public static final int SEQ_ALT   = 2;
    public static final int SEQ_AUTO  = 3;

    public static final int COL_SHUT_1PX  = 0;
    public static final int COL_SHUT_2PX  = 1;
    public static final int COL_FULL_SHUT = 2;
    public static final int COL_FULL_SBS  = 3;
    public static final int COL_ROW_1PX   = 4;
    public static final int COL_ROW_2PX   = 5;
    public static final int COL_CHK_1PX   = 6;
    public static final int COL_CHK_2PX   = 7;
    public static final int COL_MODE_COUNT = 8;

    public static final int RENDER_DUAL      = 0;
    public static final int RENDER_DIBR_Z    = 1;
    public static final int RENDER_DIBR_DAV2 = 2;

    public static final int VRR_VSYNC    = 0;
    public static final int VRR_LOCKED   = 1;

    private static volatile boolean loaded = false;
    private static volatile String loadError = null;
    private static volatile Path extractedFwPath = null;

    private NativeEmitter() {}

    @SuppressWarnings("restricted")
    public static synchronized boolean ensureLoaded(Path configDir) {
        if (loaded) return true;
        try {
            Path dir = configDir.resolve("nv3dvision");
            Files.createDirectories(dir);
            Path soPath = extractResource(RES_SO, dir.resolve("libnv3d_mc.so"));
            Path fwTarget = dir.resolve("nvstusb.fw");
            Path fwPath = extractResourceOptional(RES_FW, fwTarget);
            if (fwPath == null && Files.isRegularFile(fwTarget)) {
                fwPath = fwTarget;
            }
            extractedFwPath = fwPath;
            System.load(soPath.toAbsolutePath().toString());
            loaded = true;
            loadError = null;
            if (fwPath != null) {
                LOG.info("[nv3dvision] Loaded native VRR-wired Col-Shut1px EGL + IR driver {} (fw={})", soPath, fwPath);
            } else {
                LOG.info("[nv3dvision] Loaded native VRR-wired Col-Shut1px EGL + IR driver {} (no bundled nvstusb.fw; place yours at {} to cold-boot 0955:7003)", soPath, fwTarget);
            }
            return true;
        } catch (Throwable t) {
            loadError = t.toString();
            LOG.error("[nv3dvision] Failed to load native driver: {}", loadError);
            return false;
        }
    }

    private static Path extractResource(String resourcePath, Path target) throws IOException {
        Path p = extractResourceOptional(resourcePath, target);
        if (p == null) throw new IOException("Missing embedded resource: " + resourcePath);
        return p;
    }

    private static Path extractResourceOptional(String resourcePath, Path target) throws IOException {
        byte[] data;
        try (InputStream in = NativeEmitter.class.getResourceAsStream(resourcePath)) {
            if (in == null) return null;
            data = in.readAllBytes();
        }
        boolean needWrite = true;
        if (Files.isRegularFile(target) && Files.size(target) == data.length) {
            byte[] existing = Files.readAllBytes(target);
            if (Arrays.equals(existing, data)) needWrite = false;
        }
        if (needWrite) {
            Path tmp = target.resolveSibling(target.getFileName().toString() + ".tmp");
            Files.write(tmp, data);
            Files.move(tmp, target, java.nio.file.StandardCopyOption.REPLACE_EXISTING);
        }
        return target;
    }

    public static boolean isLoaded()     { return loaded; }
    public static String getLoadError()  { return loadError; }
    public static Path getFirmwarePath() { return extractedFwPath; }

    public static long open(Path configDir) {
        if (!ensureLoaded(configDir)) return 0L;
        String fw = extractedFwPath != null ? extractedFwPath.toAbsolutePath().toString() : null;
        return nOpen(fw);
    }

    public static boolean hasEmitter(long handle) {
        return loaded && handle != 0L && nHasEmitter(handle);
    }

    public static int presenterAttach(long handle) {
        if (!loaded || handle == 0L) return -1;
        return nPresenterAttach(handle);
    }

    public static void presenterPublish(long handle, int texL, int texR, int w, int h,
                                        boolean swapEyes, boolean calCard, int colMode, float xtalk) {
        if (loaded && handle != 0L) {
            nPresenterPublish(handle, texL, texR, w, h, swapEyes, calCard, colMode, xtalk);
        }
    }

    public static void presenterPublishDibr(long handle, int texColor, int texDepth, int w, int h,
                                            float m00, float m22, float m32, float ipd, float conv,
                                            boolean swapEyes, boolean calCard, int colMode, float xtalk) {
        if (loaded && handle != 0L) {
            nPresenterPublishDibr(handle, texColor, texDepth, w, h, m00, m22, m32, ipd, conv,
                    swapEyes, calCard, colMode, xtalk);
        }
    }

    public static void setDibrOptions(long handle, int renderMode, float stabAlpha, boolean sbs1080, String dav2Dir) {
        if (loaded && handle != 0L) {
            nSetDibrOptions(handle, renderMode, stabAlpha, sbs1080, dav2Dir);
        }
    }

    public static void dibrStats(long handle, double[] out6) {
        if (loaded && handle != 0L && out6 != null && out6.length >= 6) {
            nDibrStats(handle, out6);
        }
    }

    public static void presenterSetFlags(long handle, boolean swapEyes, boolean calCard,
                                         int colMode, float xtalk) {
        if (loaded && handle != 0L) {
            nPresenterSetFlags(handle, swapEyes, calCard, colMode, xtalk);
        }
    }

    public static void setVrr(long handle, double vrrHz, boolean vrrForce) {
        if (loaded && handle != 0L) {
            nSetVrr(handle, vrrHz, vrrForce);
        }
    }

    public static void notifyFullscreen(long handle, boolean isFullscreen) {
        if (loaded && handle != 0L) {
            nNotifyFullscreen(handle, isFullscreen);
        }
    }

    public static void presenterDetach(long handle) {
        if (loaded && handle != 0L) {
            nPresenterDetach(handle);
        }
    }

    public static int configure(long handle, double dispHz, int seq, double emitOverrideHz,
                                double phaseUs, double shutterUs) {
        if (!loaded || handle == 0L) return -1;
        return nConfigure(handle, dispHz, seq, emitOverrideHz, phaseUs, shutterUs);
    }

    public static void reacquire(long handle) {
        if (loaded && handle != 0L) nReacquire(handle);
    }

    public static int setEnabled(long handle, boolean on) {
        if (!loaded || handle == 0L) return -1;
        return nSetEnabled(handle, on);
    }

    public static long predictSlotPacked(long handle, long tNowNs) {
        if (!loaded) {
            long k = tNowNs / 11_111_111L;
            return (k << 2) | (k & 1L);
        }
        return nPredictSlotPacked(handle, tNowNs);
    }

    public static void vblankHint(long handle, long tSwapNs, long slotK) {
        if (loaded && handle != 0L) nVblankHint(handle, tSwapNs, slotK);
    }

    public static void pollInput(long handle, int[] out3) {
        if (loaded && handle != 0L && out3 != null && out3.length >= 3) {
            nPollInput(handle, out3);
        } else if (out3 != null && out3.length >= 3) {
            out3[0] = out3[1] = out3[2] = 0;
        }
    }

    public static void stats(long handle, double[] out20) {
        if (loaded && handle != 0L && out20 != null && out20.length >= 20) {
            nStats(handle, out20);
        }
    }

    /** out8: feedback usable, presented, discarded, timeline steps, display jitter rms us,
     *  commit-to-display latency us, display PLL period us, unanswered feedback requests. */
    public static void displayStats(long handle, double[] out8) {
        if (loaded && handle != 0L && out8 != null && out8.length >= 8) {
            nDisplayStats(handle, out8);
        }
    }

    public static void setColorProbe(long handle, boolean on) {
        if (loaded && handle != 0L) {
            nSetColorProbe(handle, on);
        }
    }

    public static void colorProbeStats(long handle, double[] out12) {
        if (loaded && handle != 0L && out12 != null && out12.length >= 12) {
            nColorProbeStats(handle, out12);
        }
    }

    public static int pickFreeSlot(long handle, int[] glLeftIds, int startSlot) {
        if (loaded && handle != 0L && glLeftIds != null && glLeftIds.length > 0) {
            return nPickFreeSlot(handle, glLeftIds, startSlot);
        }
        return (glLeftIds != null && glLeftIds.length > 0) ? (startSlot % glLeftIds.length) : 0;
    }

    public static double maxShutterUs(double dispHz, int seq, double emitOverrideHz) {
        if (!loaded) return 6000.0;
        return nMaxShutterUs(dispHz, seq, emitOverrideHz);
    }

    public static void waitPairBoundary(long handle, int pairDiv) {
        if (loaded && handle != 0L) nWaitPairBoundary(handle, pairDiv);
    }

    public static void close(long handle) {
        if (loaded && handle != 0L) nClose(handle);
    }

    public static long monoNs() {
        return loaded ? nMonoNs() : System.nanoTime();
    }

    private static native long nOpen(String fwPath);
    private static native boolean nHasEmitter(long ptr);
    private static native int nPresenterAttach(long ptr);
    private static native void nPresenterPublish(long ptr, int texL, int texR, int w, int h,
                                                 boolean swapEyes, boolean calCard,
                                                 int colMode, float xtalk);
    private static native void nPresenterPublishDibr(long ptr, int texColor, int texDepth, int w, int h,
                                                     float m00, float m22, float m32, float ipd, float conv,
                                                     boolean swapEyes, boolean calCard,
                                                     int colMode, float xtalk);
    private static native void nSetDibrOptions(long ptr, int renderMode, float stabAlpha,
                                               boolean sbs1080, String dav2Dir);
    private static native void nDibrStats(long ptr, double[] out6);
    private static native void nPresenterSetFlags(long ptr, boolean swapEyes, boolean calCard,
                                                  int colMode, float xtalk);
    private static native void nSetVrr(long ptr, double vrrHz, boolean vrrForce);
    private static native void nNotifyFullscreen(long ptr, boolean isFullscreen);
    private static native void nPresenterDetach(long ptr);
    private static native int nConfigure(long ptr, double dispHz, int seq,
                                         double emitOverrideHz, double phaseUs, double shutterUs);
    private static native void nReacquire(long ptr);
    private static native int nSetEnabled(long ptr, boolean on);
    private static native long nPredictSlotPacked(long ptr, long tNowNs);
    private static native void nVblankHint(long ptr, long tSwapNs, long slotK);
    private static native void nPollInput(long ptr, int[] out3);
    private static native void nStats(long ptr, double[] out20);
    private static native void nDisplayStats(long ptr, double[] out8);
    private static native void nSetColorProbe(long ptr, boolean on);
    private static native void nColorProbeStats(long ptr, double[] out12);
    private static native int nPickFreeSlot(long ptr, int[] glLeftIds, int startSlot);
    private static native double nMaxShutterUs(double dispHz, int seq, double emitOverrideHz);
    private static native void nWaitPairBoundary(long ptr, int pairDiv);
    private static native void nClose(long ptr);
    private static native long nMonoNs();
}
