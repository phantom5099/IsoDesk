package isodesk.tap.boot;

import java.lang.classfile.ClassFile;
import java.lang.classfile.ClassModel;
import java.lang.classfile.ClassTransform;
import java.lang.classfile.CodeElement;
import java.lang.classfile.CodeTransform;
import java.lang.classfile.MethodModel;
import java.lang.constant.ClassDesc;
import java.lang.constant.MethodTypeDesc;
import java.lang.instrument.ClassFileTransformer;
import java.lang.instrument.Instrumentation;
import java.security.ProtectionDomain;
import java.util.Map;
import java.util.Set;

public final class IsoDeskLwjglWeave25 {
    private static final ClassDesc BRIDGE_DESC = ClassDesc.of("isodesk.tap.boot.IsoDeskGlBridge");
    private static final ClassDesc GLFW_DESC = ClassDesc.of("org.lwjgl.glfw.GLFW");
    private static final ClassDesc SDL_VIDEO_DESC = ClassDesc.of("org.lwjgl.sdl.SDLVideo");

    private static final MethodTypeDesc SWAP_HOOK_SIG =
        MethodTypeDesc.ofDescriptor("(JLjava/lang/Class;)V");
    private static final MethodTypeDesc NAMED_BLIT_HOOK_SIG =
        MethodTypeDesc.ofDescriptor("(IIIIII)V");
    private static final MethodTypeDesc BOUND_BLIT_HOOK_SIG =
        MethodTypeDesc.ofDescriptor("(IIII)V");

    private IsoDeskLwjglWeave25() {}

    private static void grantBridgeAccess(Instrumentation inst, Module targetMod, Class<?> bridgeClass) {
        if (targetMod == null || !targetMod.isNamed() || bridgeClass == null) {
            return;
        }
        Module bridgeMod = bridgeClass.getModule();
        if (bridgeMod == null || targetMod == bridgeMod) {
            return;
        }
        inst.redefineModule(
            targetMod,
            Set.of(bridgeMod),
            Map.of(),
            Map.of(),
            Set.of(),
            Map.of());
        if (bridgeMod.isNamed()) {
            inst.redefineModule(
                bridgeMod,
                Set.of(),
                Map.of("isodesk.tap.boot", Set.of(targetMod)),
                Map.of(),
                Set.of(),
                Map.of());
        }
    }

    private static boolean isNonNative(MethodModel mm) {
        return (mm.flags().flagsMask() & ClassFile.ACC_NATIVE) == 0;
    }

    public static void install(Instrumentation inst, Class<?> bridgeClass) {
        inst.addTransformer(new ClassFileTransformer() {
            @Override
            public byte[] transform(
                Module module,
                ClassLoader loader,
                String className,
                Class<?> classBeingRedefined,
                ProtectionDomain protectionDomain,
                byte[] classfileBuffer) {
                if (className == null) {
                    return null;
                }
                final boolean isGlfw = "org/lwjgl/glfw/GLFW".equals(className);
                final boolean isSdlVideo = "org/lwjgl/sdl/SDLVideo".equals(className);
                final boolean isNamedBlit =
                    "org/lwjgl/opengl/ARBDirectStateAccess".equals(className) ||
                    "org/lwjgl/opengl/GL45".equals(className);
                final boolean isEmulatedBlit =
                    "com/mojang/renderpearl/backend/opengl/DirectStateAccess$Emulated".equals(className);
                final boolean isBoundBlit = "org/lwjgl/opengl/GL30".equals(className);

                if (!isGlfw && !isSdlVideo && !isNamedBlit && !isEmulatedBlit && !isBoundBlit) {
                    return null;
                }

                try {
                    grantBridgeAccess(inst, module, bridgeClass);
                    ClassFile cf = ClassFile.of();
                    ClassModel model = cf.parse(classfileBuffer);

                    if (isGlfw || isSdlVideo) {
                        final ClassDesc callerDesc = isSdlVideo ? SDL_VIDEO_DESC : GLFW_DESC;
                        final String swapMethod = isSdlVideo ? "SDL_GL_SwapWindow" : "glfwSwapBuffers";
                        final String swapSig = isSdlVideo ? "(J)Z" : "(J)V";

                        CodeTransform prependSwap = CodeTransform.ofStateful(() -> new CodeTransform() {
                            private boolean injected = false;
                            @Override
                            public void accept(java.lang.classfile.CodeBuilder builder, CodeElement element) {
                                if (!injected) {
                                    injected = true;
                                    builder.lload(0);
                                    builder.ldc(callerDesc);
                                    builder.invokestatic(BRIDGE_DESC, "onBeforeSwap", SWAP_HOOK_SIG);
                                }
                                builder.with(element);
                            }
                        });

                        ClassTransform ct = ClassTransform.transformingMethodBodies(
                            (MethodModel mm) -> isNonNative(mm) &&
                                                mm.methodName().equalsString(swapMethod) &&
                                                mm.methodType().equalsString(swapSig),
                            prependSwap);
                        return cf.transformClass(model, ct);
                    }

                    if (isNamedBlit || isEmulatedBlit) {
                        final String targetMethod = isEmulatedBlit ? "blitFrameBuffers" : "glBlitNamedFramebuffer";
                        final int baseSlot = isEmulatedBlit ? 1 : 0; // instance `this` sits in slot 0 for Emulated

                        CodeTransform prependNamedBlit = CodeTransform.ofStateful(() -> new CodeTransform() {
                            private boolean injected = false;
                            @Override
                            public void accept(java.lang.classfile.CodeBuilder builder, CodeElement element) {
                                if (!injected) {
                                    injected = true;
                                    builder.iload(baseSlot);
                                    builder.iload(baseSlot + 1);
                                    builder.iload(baseSlot + 2);
                                    builder.iload(baseSlot + 3);
                                    builder.iload(baseSlot + 4);
                                    builder.iload(baseSlot + 5);
                                    builder.invokestatic(BRIDGE_DESC, "onBlitNamedFbo", NAMED_BLIT_HOOK_SIG);
                                }
                                builder.with(element);
                            }
                        });

                        ClassTransform ct = ClassTransform.transformingMethodBodies(
                            (MethodModel mm) -> isNonNative(mm) &&
                                                mm.methodName().equalsString(targetMethod) &&
                                                mm.methodType().equalsString("(IIIIIIIIIIII)V"),
                            prependNamedBlit);
                        return cf.transformClass(model, ct);
                    }

                    CodeTransform prependBoundBlit = CodeTransform.ofStateful(() -> new CodeTransform() {
                        private boolean injected = false;
                        @Override
                        public void accept(java.lang.classfile.CodeBuilder builder, CodeElement element) {
                            if (!injected) {
                                injected = true;
                                builder.iload(0);
                                builder.iload(1);
                                builder.iload(2);
                                builder.iload(3);
                                builder.invokestatic(BRIDGE_DESC, "onBlitBoundFbo", BOUND_BLIT_HOOK_SIG);
                            }
                            builder.with(element);
                        }
                    });

                    ClassTransform ct = ClassTransform.transformingMethodBodies(
                        (MethodModel mm) -> isNonNative(mm) &&
                                            mm.methodName().equalsString("glBlitFramebuffer") &&
                                            mm.methodType().equalsString("(IIIIIIIIII)V"),
                        prependBoundBlit);
                    return cf.transformClass(model, ct);
                } catch (Throwable ignored) {
                    return null;
                }
            }
        }, false);
    }
}
