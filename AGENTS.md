# AGENTS.md — IsoDesk 工作约定（面向 AI 编码代理）

> 本文件是 AI 编码代理进入本仓库的**第一入口**。动代码前先读它，再按目录就近读取子规范；优先级见 §10。

---

## 1. 项目速览

| 项 | 说明 |
| --- | --- |
| 项目 | **IsoDesk** — 面向 AI 智能体的零抢占 Windows 隔离桌面运行时（MCP 服务 + 画中画实时预览与人工接管） |
| 形态 | 原生 C++23 多进程协作系统（4 个薄可执行入口）+ 可选 Java 25 OpenGL 字节码抓帧探针 |
| 核心进程 | `IsoDesk.exe`（托盘与毛玻璃画中画宿主）、`IsoDeskMcp.exe`（MCP `stdio` 接入）、`IsoDeskWorker.exe`（隔离会话内执行引擎）、`IsoDeskGuard.exe`（宿主崩溃后 ACL 与会话故障安全回收） |
| 隔离后端 | 首选微软 MXC `IsolationSession`（独立内核 `Session N`，物理鼠标键盘零干扰）；回退 `HostWindow` 同会话非激活窗口模式 |
| 构建与单测 | CMake ≥ 3.25 + Ninja + MSVC（C++23，`/W4 /WX`）；JDK ≥ 25（可选编译 `isodesk-lwjgl-tap.jar`） |
| 许可证 | MIT |

编译器参数、构建预设与外部依赖版本统一以 `CMakeLists.txt`、`CMakePresets.json` 与 `cmake/` 脚本为准，不要凭记忆引用。

---

## 2. 仓库地图

```text
.
├── AGENTS.md                 # 仓库级 AI 代理第一入口规范
├── CMakeLists.txt            # 构建目标与分层静态库定义
├── CMakePresets.json         # MSVC + Ninja 构建与测试预设
├── assets/                   # PerMonitorV2 DPI 应用清单
├── cmake/                    # 编译告警、MXC 运行时拉取、Java 探针构建脚本
├── docs/                     # 人类向架构说明、编码标准登记表与代码复核规则
├── include/                  # 外部 C/C++ OpenGL 程序可选接入的单头文件
├── src/                      # C++23 全部源码；分层与依赖铁律见 src/AGENTS.md
├── tests/                    # 离线行为单测与静态架构依赖守卫
└── tools/java/               # LWJGL / SDL3 / GLFW 零开销 OpenGL 探针；规则见 tools/java/AGENTS.md
```

**目录规则：目录跟着代码走，绝不预置空目录。** 只有落下第一行真实代码时才创建对应子目录。

---

## 3. 快速定位（我要改 X —— 去哪里）

| 你想做什么 | 去哪个层次 |
| --- | --- |
| 增改 MCP 协议帧封装、JSON 解析或通用 `ToolRegistry` | `src/core/` |
| 改 Win32 句柄 RAII、UTF-8 转换、SDDL 命名管道、共享内存帧环、WIC 编解码 | `src/win32/` |
| 改 MXC 会话创建、动态目录 ACL 授权或崩溃故障安全账本 | `src/host/`（MXC 与账本模块） |
| 改工位生命周期工具、人工协助阻塞唤醒或 Broker 协调器 | `src/host/`（Broker 与宿主工具模块） |
| 改虚拟显示器分辨率切换与逻辑桌面视口裁剪 | `src/worker/display/` |
| 改隔离会话内应用启动策略、同步命令执行或进程树管理 | `src/worker/process/` |
| 改桌面截图合成、GDI / Chromium CDP / OpenGL 共享内存 / WGC 抓帧 | `src/worker/capture/` |
| 改 UIAutomation 树采集、挂起窗口探活快检或语义锚点点击 | `src/worker/uia/` |
| 改硬件输入队列（`SendInput`）或无头窗口消息（`PostMessage`）注入 | `src/worker/input/` |
| 改 D3D11 / Direct2D / DirectComposition 毛玻璃渲染底座 | `src/render/` |
| 改画中画小窗交互、弹簧动效或人工接管鼠标映射 | `src/ui/` |
| 改四个可执行文件的启动与依赖装配 | `src/app/` |
| 改 Java 游戏（Minecraft / LWJGL / SDL3 / GLFW）离屏 FBO 抓帧探针 | `tools/java/`（先读 `tools/java/AGENTS.md`） |
| 做代码复核 | 完成实现与验证后，按 `docs/review.md` 派发独立只读复核子智能体 |

具体模块边界与 `#include` 方向约束见 `src/AGENTS.md`。

---

## 4. 跨进程与跨模块不变量（改代码前先确认未破坏）

1. **零焦点与零光标抢占**：在 `IsolationSession` 模式下，任何操作不得移动宿主机会话（`Session 1`）的物理光标或改变宿主机前台窗口；在 `HostWindow` 回退模式下，窗口启动必须带 `SW_SHOWNOACTIVATE` 且输入只走目标 `HWND` 消息投递。
2. **故障安全账本闭环**：凡向动态生成的隔离账户 SID 授予宿主机目录 NTFS ACL（含祖先目录非继承遍历权限），必须在落盘账本 `active_agent_seat.bak` 中先登记后执行；正常释放、宿主异常退出（`IsoDeskGuard`）与下次启动恢复三条路径必须幂等撤销全部临时 ACL。
3. **跨完整性级别管道安全边界**：宿主机 Broker 命名管道允许同机沙盒化 CLI（Low Integrity / AppContainer / Restricted Code）连接，但必须拒绝跨用户与匿名网络访问；会话内 Worker 管道仅允许宿主用户与当前隔离账户 SID 读写。
4. **挂起窗口非阻塞观察**：目标应用处于启动加载或消息队列挂起（`Not Responding`）态时，`desktop_observe` 与画中画后台刷帧必须在百毫秒级内跳过阻塞式 `PrintWindow` 与 UIA 查询，退回共享内存帧或最近有效帧，绝不允许单次观察阻塞数秒以上。
5. **能力自注册与零上游特判**：`core` 与 `SeatBroker` 不硬编码具体业务工具分支；桌面合成器不硬编码具体应用窗口类名分支。工具契约归属各自能力模块注册，窗口抓帧归属各自 `WindowFrameProvider` 实现。

---

## 5. 工作原则（硬性）

### 5.1 只做被要求的事

- 用户本轮没有明确要求改代码，就不改任何源码、构建脚本或文档；只读排查、分析、回答、提方案均可。
- 只做最小必要改动；不顺手重构无关模块、不重排格式、不擅自升级外部运行时版本。
- 不为「将来可能的扩展」预置虚基类、兼容层、兜底死分支或空目录（见 `docs/standards.md`）。
- 删除看似有意保留的行为或对外契约前先向用户确认。
- 需求存在歧义时先做最小范围只读调查；仍不确定就问，不猜着改。

### 5.2 改动质量与清理

- 编译告警（`/W4 /WX`）或测试失败时修根因，严禁用 `#pragma warning(disable)`、删断言、跳过测试或弱化类型绕过。
- 不制造纯格式重排或无意义重命名，避免污染 diff。
- 本轮改动范围内未被真实调用、且无外部契约或测试替身职责的死代码与重复辅助函数必须清理，复核时提供调用链证据。

### 5.3 真实性与沟通

- 没验证过的结论必须明说「未验证」，绝不把「编译过了 / 看起来对」当成「行为已验证」。
- 不编造 Win32 API 行为、文件路径、错误码或测试结果；有不同技术判断时直接给出事实依据，不客套附和。

### 5.4 每次实现任务的独立代码复核

- 每次代码修改在完成编译与相关测试验证后、向用户汇报前，必须按 `docs/review.md` 派发**独立的只读复核子智能体**执行审查；实现者不得自行出具复核结论。
- 复核发现按 `docs/review.md` 的范围、行为影响和四要素证据门槛分流处理；修复触及新路径时执行增量复核。

---

## 6. 文档规范

### 6.1 四类文档职责

见 `docs/architecture.md`（原理）、`docs/standards.md`（决策编号）、`docs/review.md`（复核规程）与各目录 `AGENTS.md`（工程约束）。`AGENTS.md` 只写规则、边界与导航，不抄写结构体字段表或函数签名副本。

### 6.2 注释纪律

- **一个注释块最多 3 行**；超出即精简或拆分。
- 注释只解释**为什么**（不显然的 Win32/WDDM/WGL/COM 陷阱、内存屏障顺序、协议兼容原因），**绝不**复述代码字面做了什么。

---

## 7. 测试与验证

### 7.1 唯一判据

改生产代码的逻辑，测试必须失败；只改不影响行为的文案、内部局部命名、注释或格式，测试不应失败。不满足该判据的用例一律不写。

### 7.2 禁止写的 8 类无效测试

1. **文案断言**：锁死面向人类阅读的提示文本或状态描述措辞。
2. **类型形状断言**：字段存在性与静态类型已由 C++ 编译器保证。
3. **符号存在性断言**：仅验证函数、类或头文件存在。
4. **常量钉死**：断言常量等于其字面量副本。
5. **测试内重写算法**：把被测实现抄一遍再与自身比对。
6. **无语义源码扫描**：除 `tests/arch_tests.cpp` 守护单向 `#include` 与禁建目录外，禁止用正则锁死代码写法。
7. **占位恒真断言**：无值校验的空跑调用。
8. **重复用例**：与已有用例覆盖同一等价类的冗余副本。

### 7.3 验证边界与零残留

- 日常修改优先运行受影响的最小测试目标（`iso_core_tests`、`iso_arch_tests`）；涉及跨进程会话或抓帧链路时按需做最小实机冒烟，测完立即释放隔离工位。
- **仓库与公共目录不留测试残留**：临时脚本、样例文件只放会话 `scratch/` 目录，验证完毕清理干净，工作区只保留被要求的改动。
- 新增或删除测试目标前先取得用户许可。

---

## 8. 常用构建与检查命令

```powershell
# 配置 Release 构建（MSVC 64 位开发者环境下）
cmake --preset release

# 编译指定目标（日常增量验证优先指定目标）
cmake --build --preset release --target iso_core_tests iso_arch_tests

# 全量编译全部可执行文件与可选 Java 探针
cmake --build --preset release

# 运行离线单元测试与静态架构守卫
ctest --preset release --output-on-failure
```

---

## 9. 提交、安全与合规红线

- **只在用户明确要求时执行 `git add` / `git commit` / `git push`**；`git status` / `git diff` / `git log` 等只读命令可自主运行。
- 严禁执行破坏性 Git 命令（`git reset --hard`、`git checkout .`、`git clean -fd`、force push、`--no-verify`）。
- 严禁提交构建产物（`build/`、`*.exe`、`*.pdb`、`*.jar`）、运行期账本、第三方商业软件/游戏界面截图或真实用户隐私数据。
- 严禁引入跨进程内存写入或远程线程注入（`VirtualAllocEx` / `CreateRemoteThread` 等）技术；外部应用协作一律走标准环境变量、命令行参数、调试协议或 `-javaagent` 标准机制。
- 新增第三方依赖必须提前获批，仅允许 MIT / Apache-2.0 / BSD / ISC 等宽松许可证，禁止 GPL / LGPL / AGPL。

---

## 10. 信息优先级

来源冲突时按以下顺序裁决：

```text
用户本轮明确指令  >  源码与 CMake 配置  >  距被改文件最近的 AGENTS.md  >  根 AGENTS.md  >  docs/  >  README.md
```
