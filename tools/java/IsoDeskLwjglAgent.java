package isodesk.tap;

import java.io.File;
import java.io.RandomAccessFile;
import java.lang.instrument.Instrumentation;
import java.lang.reflect.Method;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.IntBuffer;
import java.nio.MappedByteBuffer;
import java.nio.channels.FileChannel;

public final class IsoDeskLwjglAgent {
    private static volatile MappedByteBuffer sHeaderAndPixels;
    private static long sLastServedSeq = 0L;
    private static boolean sInCapture = false;

    private static ClassLoader sGlLoader;
    private static Method mGetFbSize;
    private static Method mGlGetIntegerv;
    private static Method mGlPixelStorei;
    private static Method mGlReadBuffer;
    private static Method mGlReadPixels;
    private static Method mGlBindBuffer;
    private static Method mGlBindFramebuffer;
    private static ByteBuffer sDirectScratch;
    private static IntBuffer sIntScratch;

    private IsoDeskLwjglAgent() {}

    public static void premain(String agentArgs, Instrumentation inst) {
        try {
            String framePath = System.getenv("ISODESK_GL_FRAME_FILE");
            if (framePath == null || framePath.isEmpty()) {
                return;
            }
            File f = new File(framePath);
            if (!f.exists()) {
                return;
            }
            if (Runtime.version().feature() < 24) {
                return;
            }
            try (RandomAccessFile raf = new RandomAccessFile(f, "rw")) {
                MappedByteBuffer buf = raf.getChannel().map(FileChannel.MapMode.READ_WRITE, 0, raf.length());
                buf.order(ByteOrder.LITTLE_ENDIAN);
                if (buf.getInt(0) != 0x49444546) {
                    return;
                }
                sHeaderAndPixels = buf;
            }
            Class<?> weaver = Class.forName("isodesk.tap.IsoDeskLwjglWeave25");
            weaver.getMethod("install", Instrumentation.class).invoke(null, inst);
        } catch (Throwable ignored) {
        }
    }

    public static void onBeforeSwap(long window, Class<?> glfwClass) {
        MappedByteBuffer shm = sHeaderAndPixels;
        if (shm == null || sInCapture || window == 0L) {
            return;
        }
        long req = shm.getLong(8);
        if (req == 0L || req == sLastServedSeq) {
            return;
        }
        sLastServedSeq = req;
        sInCapture = true;
        try {
            captureFrame(window, glfwClass, shm, req);
        } catch (Throwable ignored) {
        } finally {
            sInCapture = false;
        }
    }

    private static void ensureGlMethods(Class<?> glfwClass) throws Exception {
        ClassLoader cl = glfwClass.getClassLoader();
        if (mGlReadPixels != null && cl == sGlLoader) {
            return;
        }
        sGlLoader = cl;
        mGetFbSize = glfwClass.getMethod("glfwGetFramebufferSize", long.class, int[].class, int[].class);
        Class<?> gl11 = Class.forName("org.lwjgl.opengl.GL11C", true, cl);
        mGlGetIntegerv = gl11.getMethod("glGetInteger", int.class);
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
            Class<?> gl15 = Class.forName("org.lwjgl.opengl.GL15C", true, cl);
            mGlBindBuffer = gl15.getMethod("glBindBuffer", int.class, int.class);
        } catch (Throwable ignored) {
            mGlBindBuffer = null;
        }
        try {
            Class<?> gl30 = Class.forName("org.lwjgl.opengl.GL30C", true, cl);
            mGlBindFramebuffer = gl30.getMethod("glBindFramebuffer", int.class, int.class);
        } catch (Throwable ignored) {
            mGlBindFramebuffer = null;
        }
    }

    private static void captureFrame(long window, Class<?> glfwClass, MappedByteBuffer shm, long req) throws Exception {
        ensureGlMethods(glfwClass);
        int[] wa = new int[1];
        int[] ha = new int[1];
        mGetFbSize.invoke(null, window, wa, ha);
        int w = Math.min(wa[0], 1920);
        int h = Math.min(ha[0], 1080);
        if (w < 8 || h < 8) {
            return;
        }

        int oldAlign = (Integer) mGlGetIntegerv.invoke(null, 0x0D05 /* GL_PACK_ALIGNMENT */);
        int oldReadBuf = (Integer) mGlGetIntegerv.invoke(null, 0x0C02 /* GL_READ_BUFFER */);
        int oldPbo = 0;
        int oldFbo = 0;
        if (mGlBindBuffer != null) {
            oldPbo = (Integer) mGlGetIntegerv.invoke(null, 0x88ED /* GL_PIXEL_PACK_BUFFER_BINDING */);
            if (oldPbo != 0) mGlBindBuffer.invoke(null, 0x88EB /* GL_PIXEL_PACK_BUFFER */, 0);
        }
        if (mGlBindFramebuffer != null) {
            oldFbo = (Integer) mGlGetIntegerv.invoke(null, 0x8CA8 /* GL_READ_FRAMEBUFFER_BINDING */);
            if (oldFbo != 0) mGlBindFramebuffer.invoke(null, 0x8CA8 /* GL_READ_FRAMEBUFFER */, 0);
        }

        mGlPixelStorei.invoke(null, 0x0D05, 4);
        mGlReadBuffer.invoke(null, 0x0405 /* GL_BACK */);

        int byteCount = w * h * 4;
        if (sDirectScratch == null || sDirectScratch.capacity() < byteCount) {
            sDirectScratch = ByteBuffer.allocateDirect(byteCount).order(ByteOrder.LITTLE_ENDIAN);
            sIntScratch = sDirectScratch.asIntBuffer();
        }
        sDirectScratch.clear().limit(byteCount);
        mGlReadPixels.invoke(null, 0, 0, w, h, 0x80E1 /* GL_BGRA */, 0x1401 /* GL_UNSIGNED_BYTE */, sDirectScratch);

        mGlPixelStorei.invoke(null, 0x0D05, oldAlign);
        mGlReadBuffer.invoke(null, oldReadBuf);
        if (mGlBindBuffer != null && oldPbo != 0) mGlBindBuffer.invoke(null, 0x88EB, oldPbo);
        if (mGlBindFramebuffer != null && oldFbo != 0) mGlBindFramebuffer.invoke(null, 0x8CA8, oldFbo);

        IntBuffer dstInts = shm.duplicate().order(ByteOrder.LITTLE_ENDIAN).position(64).asIntBuffer();
        for (int y = 0; y < h; ++y) {
            int srcRowOff = (h - 1 - y) * w;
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
    }
}
