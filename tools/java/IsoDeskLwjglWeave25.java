package isodesk.tap;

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
    private static final ClassDesc AGENT_DESC = ClassDesc.of("isodesk.tap.IsoDeskLwjglAgent");
    private static final ClassDesc GLFW_DESC = ClassDesc.of("org.lwjgl.glfw.GLFW");
    private static final MethodTypeDesc HOOK_SIG =
        MethodTypeDesc.ofDescriptor("(JLjava/lang/Class;)V");

    private IsoDeskLwjglWeave25() {}

    public static void install(Instrumentation inst) {
        inst.addTransformer(new ClassFileTransformer() {
            @Override
            public byte[] transform(
                Module module,
                ClassLoader loader,
                String className,
                Class<?> classBeingRedefined,
                ProtectionDomain protectionDomain,
                byte[] classfileBuffer) {
                if (!"org/lwjgl/glfw/GLFW".equals(className)) {
                    return null;
                }
                try {
                    if (module != null && module.isNamed()) {
                        Module tapMod = IsoDeskLwjglAgent.class.getModule();
                        inst.redefineModule(
                            module,
                            Set.of(tapMod),
                            Map.of(),
                            Map.of(),
                            Set.of(),
                            Map.of());
                        if (tapMod.isNamed()) {
                            inst.redefineModule(
                                tapMod,
                                Set.of(),
                                Map.of("isodesk.tap", Set.of(module)),
                                Map.of(),
                                Set.of(),
                                Map.of());
                        }
                    }

                    ClassFile cf = ClassFile.of();
                    ClassModel model = cf.parse(classfileBuffer);
                    CodeTransform prependHook = CodeTransform.ofStateful(() -> new CodeTransform() {
                        private boolean injected = false;
                        @Override
                        public void accept(java.lang.classfile.CodeBuilder builder, CodeElement element) {
                            if (!injected) {
                                injected = true;
                                builder.lload(0);
                                builder.ldc(GLFW_DESC);
                                builder.invokestatic(AGENT_DESC, "onBeforeSwap", HOOK_SIG);
                            }
                            builder.with(element);
                        }
                    });

                    ClassTransform ct = ClassTransform.transformingMethodBodies(
                        (MethodModel mm) -> mm.methodName().equalsString("glfwSwapBuffers") &&
                                            mm.methodType().equalsString("(J)V"),
                        prependHook);
                    return cf.transformClass(model, ct);
                } catch (Throwable ignored) {
                    return null;
                }
            }
        }, false);
    }
}
