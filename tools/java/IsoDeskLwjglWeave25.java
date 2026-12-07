package isodesk.tap.boot;

import java.lang.classfile.ClassBuilder;
import java.lang.classfile.ClassElement;
import java.lang.classfile.ClassFile;
import java.lang.classfile.ClassModel;
import java.lang.classfile.ClassTransform;
import java.lang.classfile.CodeElement;
import java.lang.classfile.CodeTransform;
import java.lang.classfile.MethodModel;
import java.lang.classfile.MethodTransform;
import java.lang.constant.ClassDesc;
import java.lang.constant.MethodTypeDesc;
import java.lang.instrument.ClassFileTransformer;
import java.lang.instrument.Instrumentation;
import java.security.ProtectionDomain;
import java.util.Map;
import java.util.Set;

public final class IsoDeskLwjglWeave25 {
    private static final String NATIVE_PREFIX = "__isodesk_jni_";
    private static volatile boolean sNativePrefixActive = false;
    private static final ClassDesc BRIDGE_DESC = ClassDesc.of("isodesk.tap.boot.IsoDeskGlBridge");
    private static final ClassDesc GLFW_DESC = ClassDesc.of("org.lwjgl.glfw.GLFW");
    private static final ClassDesc SDL_VIDEO_DESC = ClassDesc.of("org.lwjgl.sdl.SDLVideo");
    private static final ClassDesc GL45C_DESC = ClassDesc.of("org.lwjgl.opengl.GL45C");
    private static final ClassDesc GL30C_DESC = ClassDesc.of("org.lwjgl.opengl.GL30C");

    private static final MethodTypeDesc SWAP_HOOK_SIG =
        MethodTypeDesc.ofDescriptor("(JLjava/lang/Class;)V");
    private static final MethodTypeDesc INTERVAL_HOOK_SIG =
        MethodTypeDesc.ofDescriptor("(I)I");
    private static final MethodTypeDesc NAMED_BLIT_HOOK_SIG =
        MethodTypeDesc.ofDescriptor("(IIIIII)V");
    private static final MethodTypeDesc BOUND_BLIT_HOOK_SIG =
        MethodTypeDesc.ofDescriptor("(IIII)V");
    private static final MethodTypeDesc NAMED_BLIT_METHOD_SIG =
        MethodTypeDesc.ofDescriptor("(IIIIIIIIIIII)V");
    private static final MethodTypeDesc BOUND_BLIT_METHOD_SIG =
        MethodTypeDesc.ofDescriptor("(IIIIIIIIII)V");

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

    private static byte[] wrapCoreNativeBlit(
        ClassFile cf,
        ClassModel model,
        ClassDesc ownerDesc,
        String methodName,
        MethodTypeDesc methodSig,
        int argCount,
        boolean namedFbo) {
        final String delegatedNativeName = NATIVE_PREFIX + methodName;
        ClassTransform ct = (ClassBuilder cb, ClassElement ce) -> {
            if (ce instanceof MethodModel mm &&
                !isNonNative(mm) &&
                (mm.flags().flagsMask() & ClassFile.ACC_STATIC) != 0 &&
                mm.methodName().equalsString(methodName) &&
                mm.methodTypeSymbol().equals(methodSig)) {
                int wrapperFlags = mm.flags().flagsMask() & ~ClassFile.ACC_NATIVE;
                int nativeDelegateFlags = ClassFile.ACC_PRIVATE | ClassFile.ACC_STATIC | ClassFile.ACC_NATIVE;
                cb.withMethod(delegatedNativeName, methodSig, nativeDelegateFlags, mb -> {});
                cb.withMethodBody(methodName, methodSig, wrapperFlags, code -> {
                    if (namedFbo) {
                        for (int i = 0; i < 6; ++i) {
                            code.iload(i);
                        }
                        code.invokestatic(BRIDGE_DESC, "onBlitNamedFbo", NAMED_BLIT_HOOK_SIG);
                    } else {
                        for (int i = 0; i < 4; ++i) {
                            code.iload(i);
                        }
                        code.invokestatic(BRIDGE_DESC, "onBlitBoundFbo", BOUND_BLIT_HOOK_SIG);
                    }
                    for (int i = 0; i < argCount; ++i) {
                        code.iload(i);
                    }
                    code.invokestatic(ownerDesc, delegatedNativeName, methodSig);
                    code.return_();
                });
            } else {
                cb.with(ce);
            }
        };
        return cf.transformClass(model, ct);
    }

    public static void install(Instrumentation inst, Class<?> bridgeClass) {
        final boolean canPrefixNative = inst.isNativeMethodPrefixSupported();
        ClassFileTransformer transformer = new ClassFileTransformer() {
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
                final boolean isGl45CoreNative = sNativePrefixActive && "org/lwjgl/opengl/GL45C".equals(className);
                final boolean isGl30CoreNative = sNativePrefixActive && "org/lwjgl/opengl/GL30C".equals(className);
                final boolean isNamedBlit =
                    "org/lwjgl/opengl/ARBDirectStateAccess".equals(className) ||
                    "org/lwjgl/opengl/GL45".equals(className);
                final boolean isRenderPearlBlit =
                    "com/mojang/renderpearl/backend/opengl/DirectStateAccess$Emulated".equals(className) ||
                    "com/mojang/renderpearl/backend/opengl/DirectStateAccess$Core".equals(className);
                final boolean isBoundBlit =
                    "org/lwjgl/opengl/GL30".equals(className) ||
                    "org/lwjgl/opengl/EXTFramebufferBlit".equals(className);

                if (!isGlfw && !isSdlVideo && !isGl45CoreNative && !isGl30CoreNative &&
                    !isNamedBlit && !isRenderPearlBlit && !isBoundBlit) {
                    return null;
                }

                try {
                    grantBridgeAccess(inst, module, bridgeClass);
                    ClassFile cf = ClassFile.of();
                    ClassModel model = cf.parse(classfileBuffer);

                    if (isGl45CoreNative) {
                        return wrapCoreNativeBlit(
                            cf, model, GL45C_DESC, "glBlitNamedFramebuffer", NAMED_BLIT_METHOD_SIG, 12, true);
                    }

                    if (isGl30CoreNative) {
                        return wrapCoreNativeBlit(
                            cf, model, GL30C_DESC, "glBlitFramebuffer", BOUND_BLIT_METHOD_SIG, 10, false);
                    }

                    if (isGlfw || isSdlVideo) {
                        final ClassDesc callerDesc = isSdlVideo ? SDL_VIDEO_DESC : GLFW_DESC;
                        final String swapMethod = isSdlVideo ? "SDL_GL_SwapWindow" : "glfwSwapBuffers";
                        final String swapSig = isSdlVideo ? "(J)Z" : "(J)V";
                        final String intervalMethod = isSdlVideo ? "SDL_GL_SetSwapInterval" : "glfwSwapInterval";
                        final String intervalSig = isSdlVideo ? "(I)Z" : "(I)V";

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

                        CodeTransform filterInterval = CodeTransform.ofStateful(() -> new CodeTransform() {
                            private boolean injected = false;
                            @Override
                            public void accept(java.lang.classfile.CodeBuilder builder, CodeElement element) {
                                if (!injected) {
                                    injected = true;
                                    builder.iload(0);
                                    builder.invokestatic(BRIDGE_DESC, "filterSwapInterval", INTERVAL_HOOK_SIG);
                                    builder.istore(0);
                                }
                                builder.with(element);
                            }
                        });

                        ClassTransform ct = (ClassBuilder cb, ClassElement ce) -> {
                            if (ce instanceof MethodModel mm && isNonNative(mm)) {
                                if (mm.methodName().equalsString(swapMethod) &&
                                    mm.methodType().equalsString(swapSig)) {
                                    cb.transformMethod(mm, MethodTransform.transformingCode(prependSwap));
                                    return;
                                }
                                if (mm.methodName().equalsString(intervalMethod) &&
                                    mm.methodType().equalsString(intervalSig)) {
                                    cb.transformMethod(mm, MethodTransform.transformingCode(filterInterval));
                                    return;
                                }
                            }
                            cb.with(ce);
                        };
                        return cf.transformClass(model, ct);
                    }

                    if (isNamedBlit || isRenderPearlBlit) {
                        final String targetMethod = isRenderPearlBlit ? "blitFrameBuffers" : "glBlitNamedFramebuffer";
                        final int baseSlot = isRenderPearlBlit ? 1 : 0; // instance `this` sits in slot 0

                        CodeTransform prependNamedBlit = CodeTransform.ofStateful(() -> new CodeTransform() {
                            private boolean injected = false;
                            @Override
                            public void accept(java.lang.classfile.CodeBuilder builder, CodeElement element) {
                                if (!injected) {
                                    injected = true;
                                    for (int i = 0; i < 6; ++i) {
                                        builder.iload(baseSlot + i);
                                    }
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

                    final String boundMethod = "org/lwjgl/opengl/EXTFramebufferBlit".equals(className)
                        ? "glBlitFramebufferEXT"
                        : "glBlitFramebuffer";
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
                                            mm.methodName().equalsString(boundMethod) &&
                                            mm.methodType().equalsString("(IIIIIIIIII)V"),
                        prependBoundBlit);
                    return cf.transformClass(model, ct);
                } catch (Throwable ignored) {
                    return null;
                }
            }
        };

        inst.addTransformer(transformer, false);
        if (canPrefixNative) {
            try {
                inst.setNativeMethodPrefix(transformer, NATIVE_PREFIX);
                sNativePrefixActive = true;
            } catch (Throwable ignored) {
                sNativePrefixActive = false;
            }
        }
    }
}
