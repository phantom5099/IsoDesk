package isodesk.tap;

import java.io.File;
import java.io.RandomAccessFile;
import java.lang.instrument.Instrumentation;
import java.net.URL;
import java.nio.ByteOrder;
import java.nio.MappedByteBuffer;
import java.nio.channels.FileChannel;
import java.security.CodeSource;
import java.util.jar.JarFile;

public final class IsoDeskLwjglAgent {
    private IsoDeskLwjglAgent() {}

    private static File resolveAgentJarFile() {
        try {
            CodeSource cs = IsoDeskLwjglAgent.class.getProtectionDomain().getCodeSource();
            if (cs != null) {
                URL loc = cs.getLocation();
                if (loc != null) {
                    File f = new File(loc.toURI());
                    if (f.isFile()) {
                        return f;
                    }
                }
            }
        } catch (Throwable ignored) {
        }
        return null;
    }

    private static File resolveFrameFile(String agentArgs, File agentJar) {
        if (agentArgs != null && !agentArgs.trim().isEmpty()) {
            File f = new File(agentArgs.trim());
            if (f.isFile()) {
                return f;
            }
        }
        String envPath = System.getenv("ISODESK_GL_FRAME_FILE");
        if (envPath != null && !envPath.trim().isEmpty()) {
            File f = new File(envPath.trim());
            if (f.isFile()) {
                return f;
            }
        }
        if (agentJar != null && agentJar.getParentFile() != null) {
            File f = new File(new File(agentJar.getParentFile(), "profiles"), "gl_frame.bin");
            if (f.isFile()) {
                return f;
            }
        }
        return null;
    }

    public static void premain(String agentArgs, Instrumentation inst) {
        try {
            if (Runtime.version().feature() < 24) {
                return;
            }
            File agentJar = resolveAgentJarFile();
            File frameFile = resolveFrameFile(agentArgs, agentJar);
            if (frameFile == null) {
                return;
            }

            MappedByteBuffer buf;
            try (RandomAccessFile raf = new RandomAccessFile(frameFile, "rw")) {
                long len = raf.length();
                long minBytes = 64L + (1920L * 1080L * 4L * 2L);
                if (len < minBytes || len > Integer.MAX_VALUE) {
                    return;
                }
                buf = raf.getChannel().map(FileChannel.MapMode.READ_WRITE, 0, len);
                buf.order(ByteOrder.LITTLE_ENDIAN);
                if (buf.getInt(0) != 0x49444546 || buf.getInt(4) != 2) {
                    return;
                }
            }

            // Expose runtime bridge & weaver on the Bootstrap ClassLoader (`null`) so isolated JPMS
            // ModuleClassLoaders (e.g. NeoForge FancyModLoader / Forge SecureModuleClassLoader whose parent
            // is PlatformClassLoader rather than AppClassLoader) can resolve `IsoDeskGlBridge` directly.
            ClassLoader targetLoader = IsoDeskLwjglAgent.class.getClassLoader();
            if (agentJar != null) {
                inst.appendToBootstrapClassLoaderSearch(new JarFile(agentJar));
                targetLoader = null;
            }

            Class<?> bridge = Class.forName("isodesk.tap.boot.IsoDeskGlBridge", true, targetLoader);
            bridge.getMethod("init", MappedByteBuffer.class, Instrumentation.class).invoke(null, buf, inst);

            Class<?> weaver = Class.forName("isodesk.tap.boot.IsoDeskLwjglWeave25", true, targetLoader);
            weaver.getMethod("install", Instrumentation.class, Class.class).invoke(null, inst, bridge);
        } catch (Throwable ignored) {
        }
    }
}
