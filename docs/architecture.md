# IsoDesk 架构设计与底层原理说明

本文档介绍 IsoDesk 的底层操作系统机制、图形采集管线、跨沙盒进程通信与安全权限回收设计。

---

## 一、为什么选用 Windows `IsolationSession`？

要在同一台 Windows 电脑上实现「AI 后台操作 GUI 应用而不打扰人类，且人类能通过小窗实时监控」，常见的桌面机制存在各自的内核边界限制：

| 机制 | 内核位置 | 键鼠焦点隔离 | 后台画面渲染 | 系统与部署门槛 |
| :--- | :--- | :--- | :--- | :--- |
| **同会话虚拟桌面**（`IVirtualDesktopManager` / 最小化隐藏） | 同 `Session 1`、同 `WinSta0\Default` | ❌ 共享唯一物理光标与前台焦点 | 最小化即停绘，Cloak 态共享焦点 | 全系统免权限 |
| **多显示器 / `IddCx` 虚拟副屏** | 同 `Session 1`、不同 `HMONITOR` | ❌ 同一二维画布，共享唯一光标与焦点 | ✅ `dwm.exe` 满帧合成 | 需安装虚拟显卡驱动（UAC）或硬件欺骗器 |
| **Win32 桌面内核对象**（`CreateDesktopW`） | 同 `Session 1`、后台 `HDESK` | ❌ `SendInput` 仅发往当前激活输入桌面 | ❌ `dwm.exe` 不合成非激活 `HDESK` | 全系统免权限 |
| **本地回环 RDP 子会话**（`WTSEnableChildSessions`） | 独立 `Session N`（`WTSActive`） | ✅ 独立光标与焦点 | ✅ 挂载远程虚拟显卡，`dwm.exe` 活跃 | ❌ 仅限专业版 / 企业版，需账户凭据 |
| **`IsolationSession`（本项目采用）** | **独立 `Session N`（`WTSDisconnected`）** | ✅ **100% 内核级独立光标与焦点** | 需针对无头会话构建专用采集管线 | ✅ **Win11 24H2+ 全版本（含家庭版），免密免 UAC** |

### 为什么 `IsolationSession` 不会抢占人类鼠标与焦点？

在 Windows NT 内核中，物理鼠标仅上报相对位移脉冲，屏幕光标坐标（`CursorPos`）、硬件输入队列（`InputQueue`）与前台激活窗口（`ForegroundWindow`）均由内核驱动 `win32k`（`win32kbase.sys` / `win32kfull.sys`）在内存中维护。

Windows 按 **Session（会话空间）** 隔离 `win32k` 实例：
- 人类桌面位于 `Session 1`，独占绑定物理 USB 键鼠与物理显示器；
- IsoDesk 通过微软签名运行时 `mxc_ffi.dll`（Microsoft Execution Containers）在 `< 1 秒` 内创建临时沙盒账户并开启独立的 `Session N`（内核为其分配完全独立的 `win32k` 内存副本）。
- 运行在 `Session N` 内部的 `IsoDeskWorker.exe` 调用 `SendInput` 或 `SetForegroundWindow` 时，内核仅修改 `Session N` 自身的虚拟光标与焦点状态，物理上无法触及 `Session 1` 的人类光标与输入焦点。

---

## 二、工程分层与多进程协同模型

### 1. 四进程职责划分

```text
[ AI 客户端 (Codex / Antigravity / Claude) ]
        │  stdio (JSON-RPC 2.0 MCP)
        ▼
[ IsoDeskMcp.exe ]  (轻量 MCP 协议网关，支持受限 CLI 沙盒环境运行)
        │  Named Pipe (低完整性 SDDL 授权)
        ▼
[ IsoDesk.exe ]     (运行于 Session 1 WinSta0\Default：系统托盘 + 毛玻璃画中画小窗 + 会话 Broker)
        │  Named Pipe (指令 RPC) + frame_ring.bin (双缓冲共享内存画面)
        ▼
[ IsoDeskWorker.exe ] (运行于隔离会话 Session N：应用拉起 / UIA 语义树提取 / 画面合成采集 / 原生输入注入)

[ IsoDeskGuard.exe ]  (独立守护进程：监听宿主进程句柄，在崩溃或被强杀时兜底销毁隔离会话并回收目录 ACL)
```

- 当从受限 CLI 沙盒启动时，`IsoDeskMcp.exe` 会优先通过 `CLSID_ShellWindows` 委托交互桌面的 `explorer.exe` 在 `WinSta0\Default` 拉起 `IsoDesk.exe` 宿主，确保小窗正常显示在用户屏幕上。
- 即使在极端环境下 `IsoDeskMcp.exe` 降级为进程内无头 `local_broker`，`IsoDesk.exe` 也会通过监听 `%LOCALAPPDATA%\IsoDesk\active_agent_seat.bak` 中的活跃 `owner_pid` 自动以镜像模式挂载对应的 `frame_ring.bin`，彻底避免跨进程“脑裂”。

### 2. 分层单向 C++23 代码架构

- **`iso_core`（`src/core/`）**：纯 C++23 核心层（零 Win32 / DirectX 头文件依赖），包含几何与分辨率解析、JSON-RPC 2.0 解析器、MCP 协议帧封装、自注册 `ToolRegistry`、UIAutomation 语义树纯函数剪枝与 `[#id]` 锚点分配、解析弹簧动画 `Spring1D` 及文本/Base64 编解码。
- **`iso_win32`（`src/win32/`）**：零业务语义的 Win32 系统底座，封装 COM/句柄 RAII、UTF-8 与同目录路径解析、SDDL 安全命名管道、双缓冲共享内存帧环 `FileBackedFrameRing`、窗口响应性短超时探针 `IsWindowResponsive` 及 WIC JPEG 编解码。
- **`iso_render`（`src/render/`）**：纯硬件图形渲染层，基于 D3D11、DXGI Flip SwapChain、Direct2D、DirectWrite 与 `Windows.UI.Composition` 实现圆角实时背景高斯模糊表面。
- **`iso_ui`（`src/ui/`）**：画中画交互层（`PipController`、`PipPainter`、`AgentPipCard`），通过窄接口与宿主解耦，实现零外框无黑边画中画小窗、悬停渐隐顶栏、滚轮无级缩放与坐标映射转发。
- **`iso_host`（`src/host/`）**：宿主机协调层（`MxcRuntime`、`AclLedger`、`SeatBroker` 与工具目录装配），管理 `IsolationSession` 生命周期、先落盘后授权的动态目录 ACL 账本及人工接管阻塞门控。
- **`iso_worker`（`src/worker/`）**：隔离会话执行层，由薄 `WorkerRpcEngine` 编排五个正交子域：`display/`（物理分辨率切换与逻辑桌面视口裁剪）、`process/`（数据驱动启动隔离、同步命令执行与进程树管理）、`uia/`（受控超时 UIA 采集与语义点击）、`capture/`（`ScreenCompositor` 与 `WindowFrameProvider` 插件链）及 `input/`（硬件输入队列与消息回退注入）。
- **`src/app/`**：四个薄可执行入口（`IsoDesk`、`IsoDeskMcp`、`IsoDeskWorker`、`IsoDeskGuard`），仅做进程级初始化与依赖装配。

---

## 三、无头会话（`WTSDisconnected`）下的画面采集管线

由于隔离会话 `Session N` 没有连接物理显示器或 RDP 客户端，会话内的 `dwm.exe` 处于休眠遮挡态（Occluded），导致传统 `GetDC(nullptr)` + `BitBlt`、`DXGI OutputDuplication` 以及 `Windows.Graphics.Capture` 无法直接捕获 DirectComposition 硬件翻转表面。IsoDesk 采用多级自适应采集管线解决该问题：

### 1. 常规窗口与客户区色彩方差判据
- 按 Z-Order 自底向上遍历隔离桌面顶层可见窗口，调用 `PrintWindow(PW_RENDERFULLCONTENT)`。
- 使用 `HasVariedVisualContent` 计算窗口客户区的量化颜色分桶数与相邻像素对比度跳变，自动识别并剔除未合成窗口常见的 `#FFFFFF` 纯白或 `#202020` 深灰空壳底板，防止误判短路后续采集通道。

### 2. 浏览器与 Electron 全彩实时推流
- **启动参数自动注入**：`BuildIsolatedAppArgs` 自动为 Edge、Chrome、Brave、VS Code 等注入独立 `--user-data-dir`（避免与宿主机单实例锁冲突）以及 `--disable-direct-composition --disable-features=DirectComposition,CalculateNativeWinOcclusion --force-renderer-accessibility`。
- **持久化无互斥 CDP 通道**：`CdpPersistentClient` 自动发现 `browser_profile`、`%TEMP%`（Playwright / Puppeteer）及 `%LOCALAPPDATA%` 下的 `DevToolsActivePort`，复用单条长连接 WebSocket 挂载 Browser 级端点（`/devtools/browser/<id>` + `Target.attachToTarget(flatten: true)`），在不挤占外部调试器的前提下以低延迟推送高清页面帧，并保留上一有效帧防止页面跳转瞬间闪黑。

### 3. OpenGL / LWJGL 3D 应用异步双缓冲直采
隔离会话启动时创建双槽共享内存映射 `gl_frame.bin`（v2 协议，通过环境变量 `ISODESK_GL_FRAME_FILE` 暴露）。画中画隐藏且无 `desktop_observe` 请求时（`stream_target_fps == 0`），渲染循环仅执行两次内存映射标量比对（开销 `< 5 ns`）；画中画处于紧凑态（`30 FPS`）或展开接管态（`60 FPS`）时，按目标帧率驱动无撕裂双槽推送：

- **Java / LWJGL（Minecraft 等）**：构建阶段在检测到 JDK 25+ 时自动编译 `isodesk-lwjgl-tap.jar`（通过 `java.lang.classfile` 与 `Can-Set-Native-Method-Prefix` 覆盖 `SDLVideo` / `GLFW` 换帧、离屏 FBO Blit 及 `GL45C` / `GL30C` 核心 Native 入口），利用按 `(window, glContext)` 绑定的双 `GL_PIXEL_PACK_BUFFER`（PBO）异步 DMA 回读，并在无头会话中把被休眠 DWM 节流至 ~24Hz 的 `SwapInterval != 0` 转换为 60Hz 虚拟 VSync 节拍。
- **原生 C / C++ OpenGL 程序**：只需包含头文件 `include/isodesk_gl_present.hpp`，在 `SwapBuffers(hdc)` 前调用一行代码即可接入双缓冲实时画面回传：

```cpp
#include "isodesk_gl_present.hpp"

// 在渲染循环的 SwapBuffers(hdc) 之前调用：
isodesk::PresentGlBackbuffer(hdc);
SwapBuffers(hdc);
```

---

## 四、目录挂载权限与故障安全回收

### 1. 祖先链非继承遍历权限（兼容 `Path.toRealPath()` 与文件监听）
隔离会话运行在独立临时账户 SID 下。当用户通过 `mount_paths` 挂载深层子目录（如 `C:\Users\Alice\Projects\Demo`）时，Java NIO `Path.toRealPath()`、Node `fs.realpath` 与 Rust `std::fs::canonicalize` 会逐级校验从盘符根目录到目标目录的父目录属性读取/遍历权限。

IsoDesk 在为目标目录授予读写继承 ACL 的同时，会沿祖先链向上通过 `SetKernelObjectSecurity` 执行 `O(1)` 单节点 DACL 写入（不递归遍历 `C:\Users\<User>` 子树，且严格保留 `SE_DACL_PROTECTED` 标志），仅授予 `NO_INHERITANCE`（仅限当前文件夹节点本身、绝不向下继承到兄弟子目录或文件）的遍历与属性读取权限（`FILE_TRAVERSE | FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | FILE_READ_EA | SYNCHRONIZE`），既保证开发工具链完全兼容，又绝不向父目录下的其他私人文件传播访问权。

### 2. 四重故障安全清理
所有临时会话 ID、沙盒账户 SID 与授权目录列表均实时持久化至 `%LOCALAPPDATA%\IsoDesk\active_agent_seat.bak`。在以下任一场景下均会自动销毁隔离会话、删除临时交换目录并精准撤销全部挂载及祖先目录 ACE：
1. AI 正常调用 `desktop_seat_release` 或用户点击小窗 `×` 按钮；
2. 进程正常退出（`std::atexit` 与析构链）；
3. 进程未捕获异常崩溃（顶层 SEH `UnhandledExceptionFilter`）；
4. 进程被任务管理器或外部宿主强制终止（独立守护进程 `IsoDeskGuard.exe` 监听父进程句柄触发清理，以及下次启动时的 `RecoverStaleAgentSeatOnStartup` 校验）。
