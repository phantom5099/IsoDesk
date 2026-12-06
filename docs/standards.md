# IsoDesk 工程标准与架构决策登记表

> 适用范围：全仓库 C++23 运行时、MCP 协议层、Windows 会话隔离层与 Java OpenGL 探针。
> 定位：后续功能方案、重构与代码复核（`docs/review.md`）的统一判据来源；引用时使用决策编号（如 `S-A02`），不在各处重复抄写论证。若本文与源码冲突，以源码为准并同步修订本文。

---

## 1. 架构与解耦决策（`S-A`）

| 编号 | 决策与理由 |
| --- | --- |
| `S-A01` | **按独立变化秘密（Parnas Secret）划分模块**，不按执行流水线步骤堆砌全能类。每个子模块只封装一个可能独立演进的系统机制（如 MXC 会话、虚拟显示视口、进程启动策略、CDP 抓帧、共享内存 OpenGL 抓帧、UIA 探活与树提取、键鼠注入、WIC 图像编解码）。 |
| `S-A02` | **禁止上游模块特判下游身份**。调度器（`SeatBroker`、`WorkerRpcRouter`）与合成器（`ScreenCompositor`）不得通过 `if (tool_name == ...)` 或 `if (window_class == ...)` 为特定下游补发副作用；副作用经窄上下文（`ToolContext` / `WorkerContext`）由拥有该语义的模块自行触发，窗口采集差异通过正交的 `WindowFrameProvider` 封装。 |
| `S-A03` | **工具定义归属业务能力域自注册，协议层零业务耦合**。`core/mcp` 仅提供通用 `ToolSpec`、`ToolRegistry` 与 JSON-RPC 2.0 封包；具体工具的名称、JSON Schema 与执行闭包由对应业务域提供，在组合根（`app/`）一次性注册，消除“改一个参数同步改三层文件”的散弹式修改与循环依赖。 |
| `S-A04` | **深模块优先（Ousterhout Deep Modules）**。对外暴露极窄接口、内部隐藏完整复杂性（如 `wic_codec` 只暴露 BGRA↔JPEG 纯内存函数，隐藏全部 COM 流与属性包细节）；拒绝不隐藏复杂度的浅层透传包装类。 |
| `S-A05` | **抽象接口最小化**。纯虚接口只设在跨层解耦边界（如 `PipController` 窄视图控制接口）、多策略可替换点（如 `WindowFrameProvider`）或必要的离线测试替身接缝；纯数据变换与算法一律使用纯函数与值类型，不为单一实现预造虚基类。 |
| `S-A06` | **单向无环依赖（ADP）与静态门禁**。层间依赖严格遵守 `src/AGENTS.md` 定义的有向无环图，并由 `tests/arch_tests.cpp` 在每次 `ctest` 时自动扫描 `#include` 与目录命名；禁建 `common`、`shared`、`util`、`utils`、`helpers` 等无归属垃圾桶模块。 |

---

## 2. C++23 类型建模与编码决策（`S-C`）

| 编号 | 决策与理由 |
| --- | --- |
| `S-C01` | **入口解析而非处处校验（Parse, Don't Validate）**。外部输入（MCP JSON 参数、分辨率 `"1280x720"`、快捷键串 `"Ctrl+Shift+I"`）在模块入口一次性解析为合法强类型结构（如 `PxSize`、虚拟键序列），内部函数直接消费已校验类型，禁止散落重复字符串切分与 `atoi`。 |
| `S-C02` | **几何坐标单位强类型区分**。物理像素（`PxPoint`/`PxSize`/`PxRect`）与设备无关像素（`DipPoint`/`DipSize`/`DipRect`）在编译期靠模板标签隔离，跨单位转换显式调用 `ToDip` / `ToPx`，杜绝高 DPI 缩放混算。 |
| `S-C03` | **同一种操作在全仓只保留唯一实现风格**。UTF-8↔UTF-16 转换、ASCII 大小写折叠、同级可执行文件定位、WIC 图像编码等基础操作统一收口至 `core/` 或 `win32/` 对应原语头，严禁在多个 `.cpp` 匿名命名空间内复制粘贴副本。 |
| `S-C04` | **统一错误值传递，禁用业务异常控制流**。可失败的系统与领域操作返回 `core::Result<T>`（`std::expected<T, Error>`）或 `core::Status`；异常仅在第三方 WinRT ABI 边界（如 WGC）局部 `try/catch` 转化为 `false` 或 `Error`。 |

---

## 3. Windows 会话隔离、并发与实时性决策（`S-W`）

| 编号 | 决策与理由 |
| --- | --- |
| `S-W01` | **挂起窗口探活短路保护**。对跨进程 `HWND` 执行同步消息型调用（`PrintWindow`、`IUIAutomation`）前，必须先通过 `IsHungAppWindow` 与短超时 `SendMessageTimeoutW(WM_NULL, ..., SMTO_ABORTIFHUNG, 80, ...)` 探活；未响应窗口立即跳过阻塞调用，并把全局 `IUIAutomation2` 连接/事务超时收紧至百毫秒级，杜绝启动加载期 20～40 秒挂起。 |
| `S-W02` | **虚拟显示模式切换 + 逻辑视口双轨机制**。优先调用精简 `DEVMODEW`（`DM_PELSWIDTH \| DM_PELSHEIGHT`）切换隔离会话物理分辨率；当无头虚拟显示驱动不支持目标分辨率（如 `1280×720`）时，启用 `DisplayViewport` 逻辑视口：自动将窗口对齐视口并按逻辑尺寸输出桌面画面与坐标映射，保证对外契约尺寸一致。 |
| `S-W03` | **无头鼠标硬件队列与客户区消息自适应**。当会话内存在鼠标设备（`SM_MOUSEPRESENT != 0`）时优先走 `SendInput` 绝对坐标硬件队列；当无头断开会话无鼠标指针（`SM_MOUSEPRESENT == 0`）时，仅用 `SendInput` 保活输入计时器，实际坐标点击落回目标子窗口 `PostMessageW` 投递。 |
| `S-W04` | **画中画后台流无锁让路**。`pip_streamer` 线程仅在 `pip_stream_requested != 0` 时工作（关闭小窗时 0% CPU），且获取 Worker 引擎锁必须使用 `std::try_to_lock`，绝不阻塞 AI 工具请求。 |
| `S-W05` | **NTFS ACL 先记账后授权，三路幂等回收**。任何宿主机目录授权变更先持久化至 `active_agent_seat.bak`（含 `owner_pid` 与非继承祖先遍历列表），由正常 `release`、`IsoDeskGuard` 进程退场监听和下次启动自检共同兜底撤销。 |

---

## 4. 测试与复核门禁决策（`S-T`）

| 编号 | 决策与理由 |
| --- | --- |
| `S-T01` | **行为导向测试判据**。遵守根 `AGENTS.md` §7：只针对可观察输入→输出与副作用编写确定性离线测试，严禁编写 8 类无信息量断言。 |
| `S-T02` | **静态架构测试常驻门禁**。`tests/arch_tests.cpp` 作为 `ctest` 必跑项，静态验证目录白名单、禁止垃圾桶命名以及单向 `#include` 规则。 |
| `S-T03` | **独立只读子智能体复核闭环**。所有代码变更在编译测试通过后，必须按 `docs/review.md` 由独立子智能体完成调用链与四路径审查后方可交付。 |
