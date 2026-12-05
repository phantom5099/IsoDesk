package isodesk.tap.boot;

import java.lang.instrument.Instrumentation;
import java.lang.reflect.Method;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.IntBuffer;
import java.nio.MappedByteBuffer;
import java.util.Map;
import java.util.Set;

public final class IsoDeskGlBridge {
    private static volatile MappedByteBuffer sShm;
    private static volatile Instrumentation sInst;
    private static long sLastServedSeq = 0L;
    private static long sFailedReq = 0L;
    private static int sFailedAttempts = 0;
    private static boolean sInCapture = false;

    // Populated by `glBlitNamedFramebuffer(readFbo, 0, ...)` / `blitFrameBuffers(readFbo, 0, ...)`
    // right before `SDL_GL_SwapWindow` / `glfwSwapBuffers` so headless WTSDisconnected sessions can
    // read directly from the offscreen FBO in VRAM even if Default Framebuffer 0 fails WGL pixel ownership.
    private static int sLastPresentReadFbo = 0;
    private static int sLastPresentWidth = 0;
    private static int sLastPresentHeight = 0;
    private static boolean sLastPresentFlipY = true;

    private static ClassLoader sResolvedGlLoader;
    private static Class<?> sGl11Class;
    private static Method mGlGetInteger;
    private static Method mGlGetIntegerv;
    private static Method mGlPixelStorei;
    private static Method mGlReadBuffer;
    private static Method mGlReadPixels;
    private static Method mGlGetTexLevelParameteri;
    private static Method mGlGetTexImage;
    private static Method mGlBindBuffer;
    private static Method mGlBindFramebuffer;

    private static Class<?> sCachedWinClass;
    private static Method mGlfwGetFbSize;
    private static Method mSdlGetWinSizeInPixels;
    private static IntBuffer sWinWBuf;
    private static IntBuffer sWinHBuf;

    private static ByteBuffer sDirectScratch;
    private static IntBuffer sIntScratch;

    private IsoDeskGlBridge() {}

    public static void init(MappedByteBuffer shm, Instrumentation inst) {
        sShm = shm;
        sInst = inst;
    }

    public static void onBlitNamedFbo(int readFbo, int drawFbo, int sx0, int sy0, int sx1, int sy1) {
        if (drawFbo == 0 && readFbo > 0) {
            int w = Math.abs(sx1 - sx0);
            int h = Math.abs(sy1 - sy0);
            if (w >= 8 && h >= 8) {
                sLastPresentReadFbo = readFbo;
                sLastPresentWidth = w;
                sLastPresentHeight = h;
                sLastPresentFlipY = (sy1 >= sy0);
            }
        }
    }

    public static void onBlitBoundFbo(int sx0, int sy0, int sx1, int sy1) {
        int w = Math.abs(sx1 - sx0);
        int h = Math.abs(sy1 - sy0);
        if (w < 8 || h < 8 || mGlGetInteger == null) {
            return;
        }
        try {
            int drawFbo = (Integer) mGlGetInteger.invoke(null, 0x8CA6 /* GL_DRAW_FRAMEBUFFER_BINDING */);
            int readFbo = (Integer) mGlGetInteger.invoke(null, 0x8CAA /* GL_READ_FRAMEBUFFER_BINDING */);
            if (drawFbo == 0 && readFbo > 0) {
                sLastPresentReadFbo = readFbo;
                sLastPresentWidth = w;
                sLastPresentHeight = h;
                sLastPresentFlipY = (sy1 >= sy0);
            }
        } catch (Throwable ignored) {
        }
    }

    public static void onBeforeSwap(long window, Class<?> callerClass) {
        MappedByteBuffer shm = sShm;
        if (shm == null || sInCapture || window == 0L) {
            return;
        }
        long req = shm.getLong(8);
        if (req == 0L || req == sLastServedSeq) {
            return;
        }
        if (req == sFailedReq && sFailedAttempts >= 4) {
            return;
        }
        sInCapture = true;
        try {
            if (captureFrame(window, callerClass, shm, req)) {
                sLastServedSeq = req;
                sFailedAttempts = 0;
            } else {
                if (sFailedReq != req) {
                    sFailedReq = req;
                    sFailedAttempts = 1;
                } else {
                    ++sFailedAttempts;
                }
            }
        } catch (Throwable ignored) {
            if (sFailedReq != req) {
                sFailedReq = req;
                sFailedAttempts = 1;
            } else {
                ++sFailedAttempts;
            }
        } finally {
            sInCapture = false;
        }
    }

    private static Class<?> findLwjglClass(String fqcn, ClassLoader hintLoader) {
        if (hintLoader != null) {
            try {
                return Class.forName(fqcn, true, hintLoader);
            } catch (Throwable ignored) {
            }
        }
        Instrumentation inst = sInst;
        if (inst != null) {
            for (Class<?> c : inst.getAllLoadedClasses()) {
                if (fqcn.equals(c.getName())) {
                    return c;
                }
            }
            for (Class<?> c : inst.getAllLoadedClasses()) {
                String n = c.getName();
                if (n.startsWith("org.lwjgl.")) {
                    ClassLoader cl = c.getClassLoader();
                    if (cl != null && cl != hintLoader) {
                        try {
                            return Class.forName(fqcn, true, cl);
                        } catch (Throwable ignored) {
                        }
                    }
                }
            }
        }
        return null;
    }

    private static void ensureModuleOpenForReflection(Class<?> targetClass) {
        Instrumentation inst = sInst;
        if (inst == null || targetClass == null) {
            return;
        }
        Module mod = targetClass.getModule();
        Module selfMod = IsoDeskGlBridge.class.getModule();
        if (mod != null && mod.isNamed() && mod != selfMod) {
            String pkg = targetClass.getPackageName();
            if (!mod.isExported(pkg, selfMod)) {
                try {
                    inst.redefineModule(
                        mod,
                        Set.of(),
                        Map.of(pkg, Set.of(selfMod)),
                        Map.of(),
                        Set.of(),
                        Map.of());
                } catch (Throwable ignored) {
                }
            }
        }
    }

    private static boolean ensureGlMethods(Class<?> callerClass) throws Exception {
        ClassLoader cl = (callerClass != null) ? callerClass.getClassLoader() : null;
        if (mGlReadPixels != null && (cl == sResolvedGlLoader || sGl11Class != null)) {
            return true;
        }
        Class<?> gl11 = findLwjglClass("org.lwjgl.opengl.GL11C", cl);
        if (gl11 == null) {
            gl11 = findLwjglClass("org.lwjgl.opengl.GL11", cl);
        }
        if (gl11 == null) {
            return false;
        }
        ensureModuleOpenForReflection(gl11);
        ClassLoader glLoader = gl11.getClassLoader();
        sGl11Class = gl11;
        sResolvedGlLoader = cl;

        mGlGetInteger = gl11.getMethod("glGetInteger", int.class);
        mGlGetIntegerv = gl11.getMethod("glGetIntegerv", int.class, int[].class);
        mGlPixelStorei = gl11.getMethod("glPixelStorei", int.class, int.class);
        mGlReadBuffer = gl11.getMethod("glReadBuffer", int.class);
        mGlReadPixels = gl11.getMethod(
            "glReadPixels",
            int.class,
            int.class,
            int.class,
            int.class,
            int.class,
            int.class,
            ByteBuffer.class);
        try {
            mGlGetTexLevelParameteri = gl11.getMethod("glGetTexLevelParameteri", int.class, int.class, int.class);
            mGlGetTexImage = gl11.getMethod(
                "glGetTexImage",
                int.class,
                int.class,
                int.class,
                int.class,
                ByteBuffer.class);
        } catch (Throwable ignored) {
            mGlGetTexLevelParameteri = null;
            mGlGetTexImage = null;
        }

        Class<?> gl15 = findLwjglClass("org.lwjgl.opengl.GL15C", glLoader);
        if (gl15 == null) gl15 = findLwjglClass("org.lwjgl.opengl.GL15", glLoader);
        if (gl15 != null) {
            ensureModuleOpenForReflection(gl15);
            try {
                mGlBindBuffer = gl15.getMethod("glBindBuffer", int.class, int.class);
            } catch (Throwable ignored) {
                mGlBindBuffer = null;
            }
        }

        Class<?> gl30 = findLwjglClass("org.lwjgl.opengl.GL30C", glLoader);
        if (gl30 == null) gl30 = findLwjglClass("org.lwjgl.opengl.GL30", glLoader);
        if (gl30 != null) {
            ensureModuleOpenForReflection(gl30);
            try {
                mGlBindFramebuffer = gl30.getMethod("glBindFramebuffer", int.class, int.class);
            } catch (Throwable ignored) {
                mGlBindFramebuffer = null;
            }
        }
        return true;
    }

    private static void queryWindowPixels(long window, Class<?> callerClass, int[] outWh) {
        if (callerClass == null || window == 0L) {
            return;
        }
        try {
            if (callerClass != sCachedWinClass) {
                ensureModuleOpenForReflection(callerClass);
                mGlfwGetFbSize = null;
                mSdlGetWinSizeInPixels = null;
                String cn = callerClass.getName();
                if ("org.lwjgl.glfw.GLFW".equals(cn)) {
                    mGlfwGetFbSize = callerClass.getMethod(
                        "glfwGetFramebufferSize", long.class, int[].class, int[].class);
                } else if ("org.lwjgl.sdl.SDLVideo".equals(cn)) {
                    mSdlGetWinSizeInPixels = callerClass.getMethod(
                        "SDL_GetWindowSizeInPixels", long.class, IntBuffer.class, IntBuffer.class);
                    if (sWinWBuf == null) {
                        sWinWBuf = ByteBuffer.allocateDirect(4).order(ByteOrder.nativeOrder()).asIntBuffer();
                        sWinHBuf = ByteBuffer.allocateDirect(4).order(ByteOrder.nativeOrder()).asIntBuffer();
                    }
                }
                sCachedWinClass = callerClass;
            }
            if (mGlfwGetFbSize != null) {
                int[] wa = new int[1];
                int[] ha = new int[1];
                mGlfwGetFbSize.invoke(null, window, wa, ha);
                outWh[0] = wa[0];
                outWh[1] = ha[0];
            } else if (mSdlGetWinSizeInPixels != null) {
                sWinWBuf.put(0, 0).clear();
                sWinHBuf.put(0, 0).clear();
                Object ok = mSdlGetWinSizeInPixels.invoke(null, window, sWinWBuf, sWinHBuf);
                if (!(ok instanceof Boolean) || (Boolean) ok) {
                    outWh[0] = sWinWBuf.get(0);
                    outWh[1] = sWinHBuf.get(0);
                }
            }
        } catch (Throwable ignored) {
        }
    }

    private static boolean hasNonBlackPixels(IntBuffer buf, int totalPx) {
        if (totalPx <= 0) return false;
        int step = Math.max(1, totalPx / 512);
        int nonBlack = 0;
        for (int i = 0; i < totalPx; i += step) {
            if ((buf.get(i) & 0x00FFFFFF) != 0) {
                if (++nonBlack >= 3) {
                    return true;
                }
            }
        }
        return false;
    }

    private static boolean captureFrame(long window, Class<?> callerClass, MappedByteBuffer shm, long req) throws Exception {
        if (!ensureGlMethods(callerClass)) {
            return false;
        }

        int w = 0;
        int h = 0;
        int presentFbo = sLastPresentReadFbo;
        boolean flipY = true;
        if (presentFbo > 0 && sLastPresentWidth >= 8 && sLastPresentHeight >= 8) {
            w = sLastPresentWidth;
            h = sLastPresentHeight;
            flipY = sLastPresentFlipY;
        }
        if (w < 8 || h < 8) {
            int[] wh = new int[2];
            queryWindowPixels(window, callerClass, wh);
            w = wh[0];
            h = wh[1];
        }
        if (w < 8 || h < 8) {
            int[] vp = new int[4];
            mGlGetIntegerv.invoke(null, 0x0BA2 /* GL_VIEWPORT */, vp);
            w = vp[2];
            h = vp[3];
        }
        w = Math.min(w, 1920);
        h = Math.min(h, 1080);
        if (w < 8 || h < 8) {
            return false;
        }

        int oldAlign = (Integer) mGlGetInteger.invoke(null, 0x0D05 /* GL_PACK_ALIGNMENT */);
        int oldRowLen = (Integer) mGlGetInteger.invoke(null, 0x0D02 /* GL_PACK_ROW_LENGTH */);
        int oldSkipPx = (Integer) mGlGetInteger.invoke(null, 0x0D04 /* GL_PACK_SKIP_PIXELS */);
        int oldSkipRows = (Integer) mGlGetInteger.invoke(null, 0x0D03 /* GL_PACK_SKIP_ROWS */);
        int oldPbo = 0;
        int oldReadFbo = 0;
        if (mGlBindBuffer != null) {
            oldPbo = (Integer) mGlGetInteger.invoke(null, 0x88ED /* GL_PIXEL_PACK_BUFFER_BINDING */);
            if (oldPbo != 0) mGlBindBuffer.invoke(null, 0x88EB /* GL_PIXEL_PACK_BUFFER */, 0);
        }
        if (mGlBindFramebuffer != null) {
            oldReadFbo = (Integer) mGlGetInteger.invoke(null, 0x8CAA /* GL_READ_FRAMEBUFFER_BINDING */);
        }

        if (oldAlign != 4) mGlPixelStorei.invoke(null, 0x0D05, 4);
        if (oldRowLen != 0) mGlPixelStorei.invoke(null, 0x0D02, 0);
        if (oldSkipPx != 0) mGlPixelStorei.invoke(null, 0x0D04, 0);
        if (oldSkipRows != 0) mGlPixelStorei.invoke(null, 0x0D03, 0);

        int totalPx = w * h;
        int byteCount = totalPx * 4;
        if (sDirectScratch == null || sDirectScratch.capacity() < byteCount) {
            sDirectScratch = ByteBuffer.allocateDirect(byteCount).order(ByteOrder.LITTLE_ENDIAN);
            sIntScratch = sDirectScratch.asIntBuffer();
        }

        boolean gotContent = false;
        try {
            // Tier 1: Read directly from the offscreen FBO blitted to Default Framebuffer 0 this frame
            // (immune to WGL Window Pixel Ownership clipping in headless WTSDisconnected sessions!).
            if (presentFbo > 0 && mGlBindFramebuffer != null) {
                sDirectScratch.clear().limit(byteCount);
                mGlBindFramebuffer.invoke(null, 0x8CA8 /* GL_READ_FRAMEBUFFER */, presentFbo);
                int fboReadBuf = (Integer) mGlGetInteger.invoke(null, 0x0C02 /* GL_READ_BUFFER */);
                if (fboReadBuf != 0x8CE0 /* GL_COLOR_ATTACHMENT0 */) {
                    mGlReadBuffer.invoke(null, 0x8CE0);
                }
                mGlReadPixels.invoke(null, 0, 0, w, h, 0x80E1 /* GL_BGRA */, 0x1401 /* GL_UNSIGNED_BYTE */, sDirectScratch);
                if (fboReadBuf != 0 && fboReadBuf != 0x8CE0) {
                    mGlReadBuffer.invoke(null, fboReadBuf);
                }
                gotContent = hasNonBlackPixels(sIntScratch, totalPx);
            }

            // Tier 2: Read from Default Framebuffer 0 (`GL_BACK`) when direct rendering or Tier 1 unavailable.
            if (!gotContent) {
                sDirectScratch.clear().limit(byteCount);
                if (mGlBindFramebuffer != null) {
                    mGlBindFramebuffer.invoke(null, 0x8CA8 /* GL_READ_FRAMEBUFFER */, 0);
                }
                int defReadBuf = (Integer) mGlGetInteger.invoke(null, 0x0C02 /* GL_READ_BUFFER */);
                // Note: On GL 3.3 Core Profile (Intel WGL), FBO 0 reports GL_BACK_LEFT (0x0402) when reading backbuffer,
                // while glReadBuffer only accepts GL_BACK (0x0405). Only switch if neither GL_BACK nor GL_BACK_LEFT!
                boolean changedDefBuf = false;
                if (defReadBuf != 0x0405 /* GL_BACK */ && defReadBuf != 0x0402 /* GL_BACK_LEFT */) {
                    mGlReadBuffer.invoke(null, 0x0405);
                    changedDefBuf = true;
                }
                mGlReadPixels.invoke(null, 0, 0, w, h, 0x80E1 /* GL_BGRA */, 0x1401 /* GL_UNSIGNED_BYTE */, sDirectScratch);
                if (changedDefBuf && defReadBuf == 0x0404 /* GL_FRONT */) {
                    mGlReadBuffer.invoke(null, 0x0404);
                }
                flipY = true;
                gotContent = hasNonBlackPixels(sIntScratch, totalPx);
            }

            // Tier 3: If headless WGL clipped Default Framebuffer 0 AND the engine presented via a textured
            // full-screen quad (`glBindTexture(GL_TEXTURE_2D, colorTex)`), read that 2D texture directly!
            if (!gotContent && mGlGetTexLevelParameteri != null && mGlGetTexImage != null) {
                int boundTex = (Integer) mGlGetInteger.invoke(null, 0x8069 /* GL_TEXTURE_BINDING_2D */);
                if (boundTex > 0) {
                    int tw = (Integer) mGlGetTexLevelParameteri.invoke(null, 0x0DE1 /* GL_TEXTURE_2D */, 0, 0x1000 /* GL_TEXTURE_WIDTH */);
                    int th = (Integer) mGlGetTexLevelParameteri.invoke(null, 0x0DE1 /* GL_TEXTURE_2D */, 0, 0x1001 /* GL_TEXTURE_HEIGHT */);
                    if (tw == w && th == h) {
                        sDirectScratch.clear().limit(byteCount);
                        mGlGetTexImage.invoke(null, 0x0DE1, 0, 0x80E1 /* GL_BGRA */, 0x1401 /* GL_UNSIGNED_BYTE */, sDirectScratch);
                        flipY = true;
                        gotContent = hasNonBlackPixels(sIntScratch, totalPx);
                    }
                }
            }
        } finally {
            if (oldAlign != 4) mGlPixelStorei.invoke(null, 0x0D05, oldAlign);
            if (oldRowLen != 0) mGlPixelStorei.invoke(null, 0x0D02, oldRowLen);
            if (oldSkipPx != 0) mGlPixelStorei.invoke(null, 0x0D04, oldSkipPx);
            if (oldSkipRows != 0) mGlPixelStorei.invoke(null, 0x0D03, oldSkipRows);
            if (mGlBindFramebuffer != null) {
                mGlBindFramebuffer.invoke(null, 0x8CA8 /* GL_READ_FRAMEBUFFER */, oldReadFbo);
            }
            if (mGlBindBuffer != null && oldPbo != 0) {
                mGlBindBuffer.invoke(null, 0x88EB /* GL_PIXEL_PACK_BUFFER */, oldPbo);
            }
        }

        IntBuffer dstInts = shm.duplicate().order(ByteOrder.LITTLE_ENDIAN).position(64).asIntBuffer();
        for (int y = 0; y < h; ++y) {
            int srcRowOff = (flipY ? (h - 1 - y) : y) * w;
            int dstRowOff = y * w;
            for (int x = 0; x < w; ++x) {
                dstInts.put(dstRowOff + x, sIntScratch.get(srcRowOff + x) | 0xFF000000);
            }
        }

        shm.putInt(24, (int) ProcessHandle.current().pid());
        shm.putInt(28, w);
        shm.putInt(32, h);
        shm.putInt(36, w * 4);
        shm.putLong(40, 0L);
        shm.putLong(16, req);
        return true;
    }
}
