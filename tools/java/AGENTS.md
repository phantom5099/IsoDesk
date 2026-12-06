# AGENTS.md — `tools/java/`（LWJGL / OpenGL 零开销抓帧探针约定）

> 本文件覆盖 `tools/java/` 下全部 Java 源码与 `cmake/BuildLwjglTapJar.cmake` 构建约束，优先级高于根 `AGENTS.md`。

---

## 1. 模块定位与加载拓扑

因为 `IsoDeskWorker` 在隔离会话内通过 `JDK_JAVA_OPTIONS=-javaagent:...` 注入 `isodesk-lwjgl-tap.jar`，会话内启动的**任何** JVM 进程（包括低版本工具链、构建器、启动器以及模块化游戏引擎）都会先进入 `premain`。

| 类 | 编译目标版本 | 类加载器归属 | 职责 |
| --- | --- | --- | --- |
| `isodesk.tap.IsoDeskLwjglAgent` | `--release 11` | `AppClassLoader` | 安全入口：检查 Java 版本（≥ 24）与 `gl_frame.bin` 魔数，将自身 Jar 挂载进 Bootstrap 搜索路径并反射激活桥接层 |
| `isodesk.tap.boot.IsoDeskGlBridge` | `--release 25` | `BootstrapClassLoader` (`null`) | 按需帧回读桥接：跨 `ModuleLayer` 解析 LWJGL OpenGL 方法、维护离屏 FBO 追踪与三级无损回读 |
| `isodesk.tap.boot.IsoDeskLwjglWeave25` | `--release 25` | `BootstrapClassLoader` (`null`) | 标准 `java.lang.classfile` 字节码织入器：拦截 GLFW / SDL3 换帧与离屏 FBO Blit 方法，开放命名模块读取权限 |

---

## 2. 硬性不变量（违反即破坏宿主游戏运行）

1. **宿主进程零干扰与零异常逃逸**：`premain`、`transform` 与所有织入钩子（`onBeforeSwap`、`onBlitNamedFbo`、`onBlitBoundFbo`）最外层必须捕获 `Throwable` 并静默降级；禁止向 `System.out` / `System.err` 打印任何日志（避免污染 CLI 工具输出流），禁止引入任何第三方 Jar 依赖。
2. **非采样帧零开销**：当 `gl_frame.bin` 中 `request_seq == 0` 或等于已服务序号时，`onBeforeSwap` 只做一次内存映射 `long` 读取比较即刻返回，不得执行任何反射、JNI 调用或堆内存分配。
3. **Bootstrap 包隔离**：`IsoDeskLwjglAgent` 位于 `isodesk.tap`，Bootstrap 类位于独立子包 `isodesk.tap.boot`，严禁合并同包以免触发 JPMS 拆分包（split package）冲突；`IsoDeskLwjglAgent` 不得出现对 `isodesk.tap.boot.*` 的静态编译期引用。
4. **OpenGL 状态零污染（`glGetError() == 0` 铁律）**：
   - 查询当前绑定读缓冲必须使用 `0x8CAA`（`GL_READ_FRAMEBUFFER_BINDING`），查询绑定写缓冲使用 `0x8CA6`（`GL_DRAW_FRAMEBUFFER_BINDING`），严禁将目标常量 `0x8CA8` / `0x8CA9` 误传给 `glGetInteger`。
   - `GL_READ_BUFFER` 属于**逐 FBO 状态**：切换或恢复 `GL_READ_BUFFER` 前必须先绑定对应 FBO；在 OpenGL 3.3 Core Profile 下，默认帧缓冲 `FBO 0` 返回 `0x0402`（`GL_BACK_LEFT`）时不得将其原样回传给 `glReadBuffer`，以免在开启 `GL_KHR_debug` 的引擎中触发 `GL_INVALID_ENUM`。
   - 采样前后必须完整保存并恢复 `GL_PACK_ALIGNMENT`、`GL_PACK_ROW_LENGTH`、`GL_PACK_SKIP_PIXELS`、`GL_PACK_SKIP_ROWS`、`GL_PIXEL_PACK_BUFFER_BINDING` 与 `GL_READ_FRAMEBUFFER_BINDING`。
5. **非 Native 方法过滤**：`IsoDeskLwjglWeave25` 织入方法体前必须检查 `!ACC_NATIVE`，绝不对 JNI `native` 方法执行字节码体变换。
