package isodesk.tap.boot;

import java.lang.instrument.Instrumentation;
import java.lang.invoke.MethodHandle;
import java.lang.invoke.MethodHandles;
import java.lang.invoke.MethodType;
import java.lang.invoke.VarHandle;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.IntBuffer;
import java.nio.MappedByteBuffer;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.locks.LockSupport;

public final class IsoDeskGlBridge {
    private static final int HEADER_BYTES = 64;
    private static final int MAX_WIDTH = 1920;
    private static final int MAX_HEIGHT = 1080;
    private static final int SLOT_CAPACITY_BYTES = MAX_WIDTH * MAX_HEIGHT * 4;
    private static final int SELF_PID = (int) ProcessHandle.current().pid();

    private static volatile MappedByteBuffer sShm;
    private static volatile Instrumentation sInst;
    private static long sLastServedReq = 0L;
    private static long sLastStreamNs = 0L;
    private static long sFailedReq = 0L;
    private static int sFailedAttempts = 0;
    private static boolean sInCapture = false;

    // Populated by `GL45C.glBlitNamedFramebuffer` / `GL30C.glBlitFramebuffer` right before `SwapBuffers`
    // so headless WTSDisconnected sessions can read directly from the offscreen FBO in VRAM.
    private static int sLastPresentReadFbo = 0;
    private static int sLastPresentWidth = 0;
    private static int sLastPresentHeight = 0;
    private static boolean sLastPresentFlipY = true;

    private static ClassLoader sResolvedGlLoader;
    private static Class<?> sGl11Class;
    private static MethodHandle mhGlGetInteger;
    private static MethodHandle mhGlGetIntegerv;
    private static MethodHandle mhGlPixelStorei;
    private static MethodHandle mhGlReadBuffer;
    private static MethodHandle mhGlReadPixelsBuf;
    private static MethodHandle mhGlReadPixelsPbo;
    private static MethodHandle mhGlGetTexLevelParameteri;
    private static MethodHandle mhGlGetTexImage;
    private static MethodHandle mhGlGenBuffers;
    private static MethodHandle mhGlBindBuffer;
    private static MethodHandle mhGlBufferData;
    private static MethodHandle mhGlMapBuffer;
    private static MethodHandle mhGlUnmapBuffer;
    private static MethodHandle mhGlBindFramebuffer;
    private static MethodHandle mhGlIsFramebuffer;

    private static Class<?> sCachedWinClass;
    private static MethodHandle mhGlfwGetFbSize;
    private static MethodHandle mhSdlGetWinSizeInPixels;
    private static MethodHandle mhGetCurrentContext;
    private static MethodHandle mhSdlSetSwapInterval;
    private static MethodHandle mhGlfwSetSwapInterval;
    private static final int[] sGlfwW = new int[1];
    private static final int[] sGlfwH = new int[1];
    private static final int[] sWinWh = new int[2];
    private static final int[] sViewportScratch = new int[4];
    private static IntBuffer sWinWBuf;
    private static IntBuffer sWinHBuf;

    private static ByteBuffer sDirectScratch;

    // Keyed by `(window, glContext)` because loaders like NeoForge destroy EarlyDisplay's GLContext
    // and create a new GLContext on the same `SDL_Window*`, invalidating prior PBO names.
    private static long sPboWindow = 0L;
    private static long sPboContext = 0L;
    private static final int[] sPboIds = new int[2];
    private static int sPboCapacity = 0;
    private static int sPboFrameW = 0;
    private static int sPboFrameH = 0;
    private static int sPboPendingIndex = 0;
    private static boolean sPboPendingFlipY = true;
    private static boolean sPboPrimed = false;
    private static int sVerifiedSourceTier = 0; // 1 = offscreen presentFbo, 2 = FBO 0
    private static ByteBuffer sMappedPboView;

    // Synthesizes 60 Hz elapsed-interval pacing in headless WTSDisconnected sessions where occluded DWM
    // would otherwise choke `wglSwapIntervalEXT(1)` (also WGL/SDL's default on new contexts) to ~24-30 Hz.
    private static volatile int sRequestedSwapInterval = 1;
    private static boolean sInternalIntervalSync = false;
    private static volatile boolean sVirtualVsync60 = false;
    private static long sLastSwapExitNs = 0L;

    private IsoDeskGlBridge() {}

    public static void init(MappedByteBuffer shm, Instrumentation inst) {
        sShm = shm;
        sInst = inst;
    }

    public static void onBlitNamedFbo(int readFbo, int drawFbo, int sx0, int sy0, int sx1, int sy1) {
        try {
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
        } catch (Throwable ignored) {
        }
    }

    public static void onBlitBoundFbo(int sx0, int sy0, int sx1, int sy1) {
        int w = Math.abs(sx1 - sx0);
        int h = Math.abs(sy1 - sy0);
        MethodHandle getInt = mhGlGetInteger;
        MappedByteBuffer shm = sShm;
        if (w < 8 || h < 8 || getInt == null || shm == null) {
            return;
        }
        try {
            if (shm.getInt(40) <= 0 && shm.getLong(8) <= sLastServedReq) {
                return;
            }
            int drawFbo = (int) getInt.invokeExact(0x8CA6 /* GL_DRAW_FRAMEBUFFER_BINDING */);
            int readFbo = (int) getInt.invokeExact(0x8CAA /* GL_READ_FRAMEBUFFER_BINDING */);
            if (drawFbo == 0 && readFbo > 0) {
                sLastPresentReadFbo = readFbo;
                sLastPresentWidth = w;
                sLastPresentHeight = h;
                sLastPresentFlipY = (sy1 >= sy0);
            }
        } catch (Throwable ignored) {
        }
    }

    public static int filterSwapInterval(int requestedInterval) {
        if (sInternalIntervalSync) {
            return requestedInterval;
        }
        sRequestedSwapInterval = requestedInterval;
        try {
            MappedByteBuffer shm = sShm;
            if (shm != null && (shm.getShort(30) & 1) != 0) {
                sVirtualVsync60 = (requestedInterval != 0);
                sLastSwapExitNs = 0L;
                return 0;
            }
        } catch (Throwable ignored) {
        }
        sVirtualVsync60 = false;
        return requestedInterval;
    }

    private static void paceVirtualVsync60() {
        if (!sVirtualVsync60) {
            return;
        }
        final long periodNs = 16_666_667L;
        long now = System.nanoTime();
        long last = sLastSwapExitNs;
        if (last != 0L) {
            long target = last + periodNs;
            long rem = target - now;
            if (rem > 0L && rem <= periodNs) {
                if (rem > 1_500_000L) {
                    LockSupport.parkNanos(rem - 1_000_000L);
                }
                while (System.nanoTime() < target) {
                    Thread.onSpinWait();
                }
            }
        }
        sLastSwapExitNs = System.nanoTime();
    }

    public static void onBeforeSwap(long window, Class<?> callerClass) {
        MappedByteBuffer shm = sShm;
        if (shm == null || sInCapture || window == 0L) {
            return;
        }
        try {
            long req = shm.getLong(8);
            int targetFps = shm.getInt(40);
            if (targetFps <= 0 && (req == 0L || req == sLastServedReq)) {
                sPboPrimed = false;
                paceVirtualVsync60();
                return;
            }

            long curCap = shm.getLong(16);
            boolean explicitReq = (req > curCap && req != sLastServedReq);
            if (!explicitReq) {
                if (targetFps <= 0) {
                    sPboPrimed = false;
                    paceVirtualVsync60();
                    return;
                }
                if (req != 0L && req == sFailedReq && sFailedAttempts >= 4) {
                    paceVirtualVsync60();
                    return;
                }
                int clampedFps = Math.min(targetFps, 120);
                long minIntervalNs = 780_000_000L / clampedFps;
                long nowNs = System.nanoTime();
                if (sLastStreamNs != 0L && (nowNs - sLastStreamNs) < minIntervalNs) {
                    paceVirtualVsync60();
                    return;
                }
                sLastStreamNs = nowNs;
            } else if (req == sFailedReq && sFailedAttempts >= 4) {
                paceVirtualVsync60();
                return;
            }

            sInCapture = true;
            try {
                if (captureFrame(window, callerClass, shm, req, explicitReq)) {
                    if (explicitReq) {
                        sLastServedReq = req;
                    }
                    sFailedAttempts = 0;
                } else if (explicitReq) {
                    recordFailure(req);
                }
            } catch (Throwable ignored) {
                if (explicitReq) {
                    recordFailure(req);
                }
            } finally {
                sInCapture = false;
            }
            paceVirtualVsync60();
        } catch (Throwable ignored) {
        } finally {
            sLastPresentReadFbo = 0;
        }
    }

    private static void recordFailure(long req) {
        if (sFailedReq != req) {
            sFailedReq = req;
            sFailedAttempts = 1;
        } else {
            ++sFailedAttempts;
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

    private static boolean ensureGlMethods(Class<?> callerClass) throws Throwable {
        ClassLoader cl = (callerClass != null) ? callerClass.getClassLoader() : null;
        if (mhGlReadPixelsBuf != null && (cl == sResolvedGlLoader || sGl11Class != null)) {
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

        MethodHandles.Lookup lk = MethodHandles.publicLookup();
        mhGlGetInteger = lk.findStatic(gl11, "glGetInteger", MethodType.methodType(int.class, int.class));
        mhGlGetIntegerv = lk.findStatic(gl11, "glGetIntegerv", MethodType.methodType(void.class, int.class, int[].class));
        mhGlPixelStorei = lk.findStatic(gl11, "glPixelStorei", MethodType.methodType(void.class, int.class, int.class));
        mhGlReadBuffer = lk.findStatic(gl11, "glReadBuffer", MethodType.methodType(void.class, int.class));
        mhGlReadPixelsBuf = lk.findStatic(
            gl11,
            "glReadPixels",
            MethodType.methodType(void.class, int.class, int.class, int.class, int.class, int.class, int.class, ByteBuffer.class));
        try {
            mhGlReadPixelsPbo = lk.findStatic(
                gl11,
                "glReadPixels",
                MethodType.methodType(void.class, int.class, int.class, int.class, int.class, int.class, int.class, long.class));
        } catch (Throwable ignored) {
            mhGlReadPixelsPbo = null;
        }
        try {
            mhGlGetTexLevelParameteri = lk.findStatic(
                gl11, "glGetTexLevelParameteri", MethodType.methodType(int.class, int.class, int.class, int.class));
            mhGlGetTexImage = lk.findStatic(
                gl11,
                "glGetTexImage",
                MethodType.methodType(void.class, int.class, int.class, int.class, int.class, ByteBuffer.class));
        } catch (Throwable ignored) {
            mhGlGetTexLevelParameteri = null;
            mhGlGetTexImage = null;
        }

        Class<?> gl15 = findLwjglClass("org.lwjgl.opengl.GL15C", glLoader);
        if (gl15 == null) gl15 = findLwjglClass("org.lwjgl.opengl.GL15", glLoader);
        if (gl15 != null) {
            ensureModuleOpenForReflection(gl15);
            try {
                mhGlBindBuffer = lk.findStatic(gl15, "glBindBuffer", MethodType.methodType(void.class, int.class, int.class));
                mhGlGenBuffers = lk.findStatic(gl15, "glGenBuffers", MethodType.methodType(int.class));
                mhGlBufferData = lk.findStatic(gl15, "glBufferData", MethodType.methodType(void.class, int.class, long.class, int.class));
                mhGlMapBuffer = lk.findStatic(
                    gl15,
                    "glMapBuffer",
                    MethodType.methodType(ByteBuffer.class, int.class, int.class, long.class, ByteBuffer.class));
                mhGlUnmapBuffer = lk.findStatic(gl15, "glUnmapBuffer", MethodType.methodType(boolean.class, int.class));
            } catch (Throwable ignored) {
                mhGlGenBuffers = null;
                mhGlBufferData = null;
                mhGlMapBuffer = null;
                mhGlUnmapBuffer = null;
            }
        }

        Class<?> gl30 = findLwjglClass("org.lwjgl.opengl.GL30C", glLoader);
        if (gl30 == null) gl30 = findLwjglClass("org.lwjgl.opengl.GL30", glLoader);
        if (gl30 != null) {
            ensureModuleOpenForReflection(gl30);
            try {
                mhGlBindFramebuffer = lk.findStatic(gl30, "glBindFramebuffer", MethodType.methodType(void.class, int.class, int.class));
                mhGlIsFramebuffer = lk.findStatic(gl30, "glIsFramebuffer", MethodType.methodType(boolean.class, int.class));
            } catch (Throwable ignored) {
                mhGlBindFramebuffer = null;
                mhGlIsFramebuffer = null;
            }
        }
        return true;
    }

    private static void ensureWindowMethods(Class<?> callerClass) {
        if (callerClass == null || callerClass == sCachedWinClass) {
            return;
        }
        try {
            ensureModuleOpenForReflection(callerClass);
            mhGlfwGetFbSize = null;
            mhSdlGetWinSizeInPixels = null;
            mhGetCurrentContext = null;
            mhSdlSetSwapInterval = null;
            mhGlfwSetSwapInterval = null;
            MethodHandles.Lookup lk = MethodHandles.publicLookup();
            String cn = callerClass.getName();
            if ("org.lwjgl.glfw.GLFW".equals(cn)) {
                mhGlfwGetFbSize = lk.findStatic(
                    callerClass, "glfwGetFramebufferSize", MethodType.methodType(void.class, long.class, int[].class, int[].class));
                mhGetCurrentContext = lk.findStatic(
                    callerClass, "glfwGetCurrentContext", MethodType.methodType(long.class));
                mhGlfwSetSwapInterval = lk.findStatic(
                    callerClass, "glfwSwapInterval", MethodType.methodType(void.class, int.class));
            } else if ("org.lwjgl.sdl.SDLVideo".equals(cn)) {
                mhSdlGetWinSizeInPixels = lk.findStatic(
                    callerClass, "SDL_GetWindowSizeInPixels", MethodType.methodType(boolean.class, long.class, IntBuffer.class, IntBuffer.class));
                mhGetCurrentContext = lk.findStatic(
                    callerClass, "SDL_GL_GetCurrentContext", MethodType.methodType(long.class));
                mhSdlSetSwapInterval = lk.findStatic(
                    callerClass, "SDL_GL_SetSwapInterval", MethodType.methodType(boolean.class, int.class));
                if (sWinWBuf == null) {
                    sWinWBuf = ByteBuffer.allocateDirect(4).order(ByteOrder.nativeOrder()).asIntBuffer();
                    sWinHBuf = ByteBuffer.allocateDirect(4).order(ByteOrder.nativeOrder()).asIntBuffer();
                }
            }
            sCachedWinClass = callerClass;
        } catch (Throwable ignored) {
        }
    }

    private static long queryCurrentContext(Class<?> callerClass) {
        ensureWindowMethods(callerClass);
        if (mhGetCurrentContext != null) {
            try {
                return (long) mhGetCurrentContext.invokeExact();
            } catch (Throwable ignored) {
            }
        }
        return 0L;
    }

    private static void enforceHeadlessSwapIntervalZero(Class<?> callerClass, MappedByteBuffer shm) {
        if (shm == null || (shm.getShort(30) & 1) == 0) {
            return;
        }
        ensureWindowMethods(callerClass);
        sVirtualVsync60 = (sRequestedSwapInterval != 0);
        sLastSwapExitNs = 0L;
        sInternalIntervalSync = true;
        try {
            if (mhSdlSetSwapInterval != null) {
                if ((boolean) mhSdlSetSwapInterval.invokeExact(0)) {
                    // Unthrottled native WGL swap interval on new context.
                }
            } else if (mhGlfwSetSwapInterval != null) {
                mhGlfwSetSwapInterval.invokeExact(0);
            }
        } catch (Throwable ignored) {
        } finally {
            sInternalIntervalSync = false;
        }
    }

    private static void queryWindowPixels(long window, Class<?> callerClass, int[] outWh) {
        outWh[0] = 0;
        outWh[1] = 0;
        if (callerClass == null || window == 0L) {
            return;
        }
        try {
            ensureWindowMethods(callerClass);
            if (mhGlfwGetFbSize != null) {
                sGlfwW[0] = 0;
                sGlfwH[0] = 0;
                mhGlfwGetFbSize.invokeExact(window, sGlfwW, sGlfwH);
                outWh[0] = sGlfwW[0];
                outWh[1] = sGlfwH[0];
            } else if (mhSdlGetWinSizeInPixels != null) {
                sWinWBuf.put(0, 0).clear();
                sWinHBuf.put(0, 0).clear();
                boolean ok = (boolean) mhSdlGetWinSizeInPixels.invokeExact(window, sWinWBuf, sWinHBuf);
                if (ok) {
                    outWh[0] = sWinWBuf.get(0);
                    outWh[1] = sWinHBuf.get(0);
                }
            }
        } catch (Throwable ignored) {
        }
    }

    private static boolean hasNonBlackBytes(ByteBuffer buf, int byteCount) {
        int totalPx = byteCount >>> 2;
        if (totalPx <= 0) return false;
        int stepPx = Math.max(1, totalPx / 512);
        int stepBytes = stepPx << 2;
        int nonBlack = 0;
        for (int off = 0; off + 3 < byteCount; off += stepBytes) {
            int b0 = buf.get(off) & 0xFF;
            int b1 = buf.get(off + 1) & 0xFF;
            int b2 = buf.get(off + 2) & 0xFF;
            if ((b0 | b1 | b2) != 0 && ++nonBlack >= 3) {
                return true;
            }
        }
        return false;
    }

    private static void publishToShmSlot(
        MappedByteBuffer shm,
        ByteBuffer srcBytes,
        int byteCount,
        int w,
        int h,
        boolean flipY,
        long req,
        boolean explicitReq) {
        int curActive = shm.getShort(28) & 1;
        int nextSlot = curActive ^ 1;
        int dstOffset = HEADER_BYTES + nextSlot * SLOT_CAPACITY_BYTES;

        ByteBuffer srcView = srcBytes.duplicate();
        srcView.position(0).limit(byteCount);
        ByteBuffer dstView = shm.duplicate();
        dstView.position(dstOffset).limit(dstOffset + byteCount);
        dstView.put(srcView);

        shm.putInt(24, SELF_PID);
        shm.putLong(32, 0L);
        shm.putShort(44 + nextSlot * 2, (short) w);
        shm.putShort(48 + nextSlot * 2, (short) h);
        shm.putInt(52 + nextSlot * 4, w * 4);
        shm.putShort(60 + nextSlot * 2, (short) (flipY ? 1 : 0));

        long curCap = shm.getLong(16);
        long nextCap = explicitReq ? Math.max(curCap + 1L, req) : (curCap + 1L);
        VarHandle.fullFence();
        shm.putShort(28, (short) nextSlot);
        VarHandle.releaseFence();
        shm.putLong(16, nextCap);
    }

    private static boolean submitReadFromTier(int tier, int presentFbo, int w, int h, int byteCount, boolean intoBoundPbo) throws Throwable {
        if (tier == 1) {
            if (presentFbo <= 0 || mhGlBindFramebuffer == null) {
                return false;
            }
            if (mhGlIsFramebuffer != null && !(boolean) mhGlIsFramebuffer.invokeExact(presentFbo)) {
                sLastPresentReadFbo = 0;
                if (sVerifiedSourceTier == 1) {
                    sVerifiedSourceTier = 0;
                }
                return false;
            }
            mhGlBindFramebuffer.invokeExact(0x8CA8 /* GL_READ_FRAMEBUFFER */, presentFbo);
            int fboReadBuf = (int) mhGlGetInteger.invokeExact(0x0C02 /* GL_READ_BUFFER */);
            if (fboReadBuf != 0x8CE0 /* GL_COLOR_ATTACHMENT0 */) {
                mhGlReadBuffer.invokeExact(0x8CE0);
            }
            if (intoBoundPbo) {
                mhGlReadPixelsPbo.invokeExact(0, 0, w, h, 0x80E1 /* GL_BGRA */, 0x1401 /* GL_UNSIGNED_BYTE */, 0L);
            } else {
                sDirectScratch.clear().limit(byteCount);
                mhGlReadPixelsBuf.invokeExact(0, 0, w, h, 0x80E1, 0x1401, sDirectScratch);
            }
            if (fboReadBuf != 0x8CE0) {
                mhGlReadBuffer.invokeExact(fboReadBuf);
            }
            return true;
        }
        if (tier == 2) {
            if (mhGlBindFramebuffer != null) {
                mhGlBindFramebuffer.invokeExact(0x8CA8 /* GL_READ_FRAMEBUFFER */, 0);
            }
            int defReadBuf = (int) mhGlGetInteger.invokeExact(0x0C02 /* GL_READ_BUFFER */);
            // Never pass GL_BACK_LEFT (0x0402) or GL_FRONT_LEFT (0x0400) back to glReadBuffer on FBO 0 under GL 3.3+ Core Profile.
            boolean changedDefBuf = false;
            if (defReadBuf != 0x0405 /* GL_BACK */ && defReadBuf != 0x0402 /* GL_BACK_LEFT */) {
                mhGlReadBuffer.invokeExact(0x0405);
                changedDefBuf = true;
            }
            if (intoBoundPbo) {
                mhGlReadPixelsPbo.invokeExact(0, 0, w, h, 0x80E1, 0x1401, 0L);
            } else {
                sDirectScratch.clear().limit(byteCount);
                mhGlReadPixelsBuf.invokeExact(0, 0, w, h, 0x80E1, 0x1401, sDirectScratch);
            }
            if (changedDefBuf) {
                if (defReadBuf == 0x0404 /* GL_FRONT */ || defReadBuf == 0x0400 /* GL_FRONT_LEFT */) {
                    mhGlReadBuffer.invokeExact(0x0404);
                } else if (defReadBuf == 0 /* GL_NONE */) {
                    mhGlReadBuffer.invokeExact(0);
                }
            }
            return true;
        }
        return false;
    }

    private static boolean captureFrame(
        long window,
        Class<?> callerClass,
        MappedByteBuffer shm,
        long req,
        boolean explicitReq) throws Throwable {
        if (!ensureGlMethods(callerClass)) {
            return false;
        }

        long curCtx = queryCurrentContext(callerClass);
        if (window != sPboWindow || curCtx != sPboContext) {
            sPboWindow = window;
            sPboContext = curCtx;
            sPboIds[0] = 0;
            sPboIds[1] = 0;
            sPboCapacity = 0;
            sPboFrameW = 0;
            sPboFrameH = 0;
            sPboPrimed = false;
            sVerifiedSourceTier = 0;
            sLastPresentReadFbo = 0;
            sMappedPboView = null;
            enforceHeadlessSwapIntervalZero(callerClass, shm);
        }

        int w = 0;
        int h = 0;
        int presentFbo = sLastPresentReadFbo;
        boolean presentFlipY = true;
        if (presentFbo > 0 && sLastPresentWidth >= 8 && sLastPresentHeight >= 8) {
            w = sLastPresentWidth;
            h = sLastPresentHeight;
            presentFlipY = sLastPresentFlipY;
        }
        if (w < 8 || h < 8) {
            queryWindowPixels(window, callerClass, sWinWh);
            w = sWinWh[0];
            h = sWinWh[1];
        }
        if (w < 8 || h < 8) {
            mhGlGetIntegerv.invokeExact(0x0BA2 /* GL_VIEWPORT */, sViewportScratch);
            w = sViewportScratch[2];
            h = sViewportScratch[3];
        }
        w = Math.min(w, MAX_WIDTH);
        h = Math.min(h, MAX_HEIGHT);
        if (w < 8 || h < 8) {
            return false;
        }

        int oldAlign = (int) mhGlGetInteger.invokeExact(0x0D05 /* GL_PACK_ALIGNMENT */);
        int oldRowLen = (int) mhGlGetInteger.invokeExact(0x0D02 /* GL_PACK_ROW_LENGTH */);
        int oldSkipPx = (int) mhGlGetInteger.invokeExact(0x0D04 /* GL_PACK_SKIP_PIXELS */);
        int oldSkipRows = (int) mhGlGetInteger.invokeExact(0x0D03 /* GL_PACK_SKIP_ROWS */);
        int oldPbo = 0;
        int oldReadFbo = 0;
        boolean touchedPboBinding = false;
        if (mhGlBindBuffer != null) {
            oldPbo = (int) mhGlGetInteger.invokeExact(0x88ED /* GL_PIXEL_PACK_BUFFER_BINDING */);
        }
        if (mhGlBindFramebuffer != null) {
            oldReadFbo = (int) mhGlGetInteger.invokeExact(0x8CAA /* GL_READ_FRAMEBUFFER_BINDING */);
        }

        if (oldAlign != 4) mhGlPixelStorei.invokeExact(0x0D05, 4);
        if (oldRowLen != 0) mhGlPixelStorei.invokeExact(0x0D02, 0);
        if (oldSkipPx != 0) mhGlPixelStorei.invokeExact(0x0D04, 0);
        if (oldSkipRows != 0) mhGlPixelStorei.invokeExact(0x0D03, 0);

        int byteCount = w * h * 4;
        boolean canUseAsyncPbo = !explicitReq &&
            mhGlReadPixelsPbo != null &&
            mhGlGenBuffers != null &&
            mhGlBindBuffer != null &&
            mhGlBufferData != null &&
            mhGlMapBuffer != null &&
            mhGlUnmapBuffer != null;

        boolean published = false;
        try {
            if (canUseAsyncPbo) {
                if (sPboIds[0] == 0 || sPboCapacity < byteCount || w != sPboFrameW || h != sPboFrameH) {
                    if (sPboIds[0] == 0) {
                        sPboIds[0] = (int) mhGlGenBuffers.invokeExact();
                        sPboIds[1] = (int) mhGlGenBuffers.invokeExact();
                    }
                    touchedPboBinding = true;
                    mhGlBindBuffer.invokeExact(0x88EB /* GL_PIXEL_PACK_BUFFER */, sPboIds[0]);
                    mhGlBufferData.invokeExact(0x88EB, (long) byteCount, 0x88E1 /* GL_STREAM_READ */);
                    mhGlBindBuffer.invokeExact(0x88EB, sPboIds[1]);
                    mhGlBufferData.invokeExact(0x88EB, (long) byteCount, 0x88E1);
                    sPboCapacity = byteCount;
                    sPboFrameW = w;
                    sPboFrameH = h;
                    sPboPrimed = false;
                    sPboPendingIndex = 0;
                }

                // Stage 1: Harvest previous frame's completed PBO DMA without stalling the current GPU command queue.
                if (sPboPrimed) {
                    touchedPboBinding = true;
                    mhGlBindBuffer.invokeExact(0x88EB, sPboIds[sPboPendingIndex]);
                    ByteBuffer mapped = (ByteBuffer) mhGlMapBuffer.invokeExact(
                        0x88EB, 0x88B8 /* GL_READ_ONLY */, (long) byteCount, sMappedPboView);
                    if (mapped != null) {
                        sMappedPboView = mapped;
                        if (hasNonBlackBytes(mapped, byteCount)) {
                            publishToShmSlot(shm, mapped, byteCount, w, h, sPboPendingFlipY, req, false);
                            published = true;
                        } else {
                            sVerifiedSourceTier = 0;
                        }
                        if (!(boolean) mhGlUnmapBuffer.invokeExact(0x88EB)) {
                            sVerifiedSourceTier = 0;
                        }
                    } else {
                        sVerifiedSourceTier = 0;
                    }
                    sPboPrimed = false;
                }

                if (sVerifiedSourceTier == 1 && presentFbo <= 0) {
                    sVerifiedSourceTier = 0;
                }

                // Stage 2: Enqueue asynchronous PBO DMA for the current frame if the active tier is verified.
                if (sVerifiedSourceTier == 1 || sVerifiedSourceTier == 2) {
                    int nextPboIdx = sPboPendingIndex ^ 1;
                    boolean nextFlipY = (sVerifiedSourceTier == 1) ? presentFlipY : true;
                    touchedPboBinding = true;
                    mhGlBindBuffer.invokeExact(0x88EB, sPboIds[nextPboIdx]);
                    if (submitReadFromTier(sVerifiedSourceTier, presentFbo, w, h, byteCount, true)) {
                        sPboPendingIndex = nextPboIdx;
                        sPboPendingFlipY = nextFlipY;
                        sPboPrimed = true;
                        if (published) {
                            return true;
                        }
                    }
                }
            }

            // Synchronous 3-tier fallback (used on first frame discovery, explicit AI `desktop_observe`, or FBO transitions).
            if (!published) {
                sPboPrimed = false;
                if (mhGlBindBuffer != null && (oldPbo != 0 || touchedPboBinding)) {
                    touchedPboBinding = true;
                    mhGlBindBuffer.invokeExact(0x88EB, 0);
                }
                if (sDirectScratch == null || sDirectScratch.capacity() < byteCount) {
                    sDirectScratch = ByteBuffer.allocateDirect(byteCount).order(ByteOrder.LITTLE_ENDIAN);
                }

                boolean gotContent = false;
                boolean syncFlipY = true;
                if (presentFbo > 0 && submitReadFromTier(1, presentFbo, w, h, byteCount, false)) {
                    if (hasNonBlackBytes(sDirectScratch, byteCount)) {
                        gotContent = true;
                        syncFlipY = presentFlipY;
                        sVerifiedSourceTier = 1;
                    }
                }
                if (!gotContent && submitReadFromTier(2, 0, w, h, byteCount, false)) {
                    if (hasNonBlackBytes(sDirectScratch, byteCount)) {
                        gotContent = true;
                        syncFlipY = true;
                        sVerifiedSourceTier = 2;
                    }
                }
                if (!gotContent && mhGlGetTexLevelParameteri != null && mhGlGetTexImage != null) {
                    int boundTex = (int) mhGlGetInteger.invokeExact(0x8069 /* GL_TEXTURE_BINDING_2D */);
                    if (boundTex > 0) {
                        int tw = (int) mhGlGetTexLevelParameteri.invokeExact(0x0DE1 /* GL_TEXTURE_2D */, 0, 0x1000 /* GL_TEXTURE_WIDTH */);
                        int th = (int) mhGlGetTexLevelParameteri.invokeExact(0x0DE1, 0, 0x1001 /* GL_TEXTURE_HEIGHT */);
                        if (tw == w && th == h) {
                            sDirectScratch.clear().limit(byteCount);
                            mhGlGetTexImage.invokeExact(0x0DE1, 0, 0x80E1, 0x1401, sDirectScratch);
                            if (hasNonBlackBytes(sDirectScratch, byteCount)) {
                                gotContent = true;
                                syncFlipY = true;
                                sVerifiedSourceTier = 0;
                            }
                        }
                    }
                }

                // Publish even if momentarily dark after probing all tiers so explicit requests never hang waiting.
                publishToShmSlot(shm, sDirectScratch, byteCount, w, h, syncFlipY, req, explicitReq);
                published = true;

                // Prime async PBO right away if we just discovered a valid FBO tier during continuous streaming.
                if (canUseAsyncPbo && !sPboPrimed && (sVerifiedSourceTier == 1 || sVerifiedSourceTier == 2)) {
                    int nextPboIdx = sPboPendingIndex ^ 1;
                    touchedPboBinding = true;
                    mhGlBindBuffer.invokeExact(0x88EB, sPboIds[nextPboIdx]);
                    if (submitReadFromTier(sVerifiedSourceTier, presentFbo, w, h, byteCount, true)) {
                        sPboPendingIndex = nextPboIdx;
                        sPboPendingFlipY = (sVerifiedSourceTier == 1) ? presentFlipY : true;
                        sPboPrimed = true;
                    }
                }
            }
        } finally {
            if (oldAlign != 4) mhGlPixelStorei.invokeExact(0x0D05, oldAlign);
            if (oldRowLen != 0) mhGlPixelStorei.invokeExact(0x0D02, oldRowLen);
            if (oldSkipPx != 0) mhGlPixelStorei.invokeExact(0x0D04, oldSkipPx);
            if (oldSkipRows != 0) mhGlPixelStorei.invokeExact(0x0D03, oldSkipRows);
            if (mhGlBindFramebuffer != null) {
                mhGlBindFramebuffer.invokeExact(0x8CA8 /* GL_READ_FRAMEBUFFER */, oldReadFbo);
            }
            if (mhGlBindBuffer != null && (touchedPboBinding || oldPbo != 0)) {
                mhGlBindBuffer.invokeExact(0x88EB /* GL_PIXEL_PACK_BUFFER */, oldPbo);
            }
        }
        return published;
    }
}
