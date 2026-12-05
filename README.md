# IsoDesk — Windows 隔离桌面 MCP 服务器（含无边框画中画与 AI 互斥锁）

**IsoDesk** 是一个零 WebView 开销、纯现代 C++23 编写的 **Windows 隔离桌面即 MCP（Desktop-as-MCP）** 工具。它利用 Windows 11 原生 `IsolationSession`（Microsoft Execution Containers）在 `< 1 秒` 内冷启动一个**拥有独立光标、独立焦点、独立临时账户安全边界**的后台桌面工位，让 OpenAI Codex、Antigravity、Claude Code 等 AI Agent 在后台操控浏览器和桌面 GUI 应用时**彻底告别抢占人类鼠标与键盘焦点**。

同时，IsoDesk 自带一个**不改动任何系统桌面图标与任务栏设置**的轻量级系统托盘宿主（`IsoDesk.exe`）与**浏览器级无边框、零黑边画中画小窗（Browser-style Frameless PiP）**，支持悬停自动显隐控件、滚轮无级缩放、随时暂停/恢复 AI 操作与人工扫码接管；也支持 `--headless` 纯无头命令行运行。

---

## 核心特性

- **零抢占并行协同**：基于 Windows `IsolationSession` 原生会话级隔离（全版本 Windows 11 24H2/25H2 可用，含家庭版，免密码、免 UAC）。
- **无边框零黑边浏览器画中画（PiP）与真实 AI 暂停锁**：
  - 空闲 `0% CPU`，不隐藏桌面图标、不改任务栏设置，通过 `CLSID_ShellWindows` 确保在受限沙盒 CLI 下也能稳定在交互桌面（`WinSta0\Default`）弹出小窗；
  - 画面 `1:1` 满幅贴合、零黑边、零外框线，鼠标移开自动隐藏全部顶栏与按钮，支持按住任意位置拖拽、滚轮无级缩放（`0.72x ~ 1.65x`）及双击放大/还原；
  - **窗口缩放与模型锁解耦**：点击 `放大` 可随时高清查看与交互而不打断模型；点击 **`⏸ 暂停 AI`** 则在底层 Broker 条件变量上真正挂起阻塞后续 MCP 工具请求，待人工操作完毕点击 **`▶ 恢复 AI`** 后无缝放行；当模型主动调用 `desktop_request_human_help`（如遇到登录二维码、2FA）时弹出 **`✓ 完成继续`** 按钮。
- **支持 `--headless` 纯无头模式**：传入 `--headless` 参数即可完全不启动托盘与小窗进程，仅作为纯后台命令行 MCP 运行。
- **无头浏览器与 OpenGL 3D 游戏全彩直采**：
  - 浏览器：自动解析 `msedge.exe` / `chrome.exe`，默认最大化满幅渲染并自动隔离 `--user-data-dir`（不与宿主机浏览器冲突），通过本地回环 `DevToolsActivePort` + `WinHTTP` WebSocket 捕获高清全彩网页与 DOM UIAutomation 语义树；
  - OpenGL / LWJGL（Minecraft 等）：自动将隔离会话虚拟桌面切换至 `1920×1080`，并通过按需零损耗（平时 `< 5 ns`）的 `isodesk-lwjgl-tap.jar`（Java 25 `java.lang.classfile` 织入 `GLFW.glfwSwapBuffers`）及 `include/isodesk_gl_present.hpp` 回传完整全彩硬件加速游戏帧。
- **挂载目录 `Path.toRealPath()` 与文件监听全兼容**：挂载宿主机子目录时，自动通过 `SetKernelObjectSecurity`（`O(1)` 单节点写入，保护 `SE_DACL_PROTECTED`）为祖先目录授予不向下继承的最小属性遍历权限，完美支持 Java NIO `Path.toRealPath()`、`WatchService`、Node `realpath` 与 Rust `canonicalize`，并在释放会话或异常退出时精准回收。

---

## 构建方式

要求：Windows 11（SDK `10.0.26100.0+`）、MSVC 2022（C++23）、CMake `3.25+`、Ninja。

```powershell
cmake --preset release
cmake --build --preset release
ctest --preset release --output-on-failure
```

构建产物位于 `build/release/`：
- `IsoDeskMcp.exe`：标准 `stdio` MCP 服务器入口（默认自动连接或拉起 `IsoDesk.exe` 托盘小窗；加 `--headless` 则纯无头运行）
- `IsoDesk.exe`：轻量级系统托盘与毛玻璃画中画小窗宿主
- `IsoDeskWorker.exe`：运行在隔离会话内部的 UIA / 输入注入 / 画面采集工作端
- `IsoDeskGuard.exe`：进程异常退出时的隔离会话兜底清理守护
- `mxc_ffi.dll`：CMake 构建阶段自动拉取的微软签名 `IsolationSession` 运行时库

---

## 接入配置

### 1. OpenAI Codex

```powershell
# 默认模式（带右下角无边框画中画小窗与人工接管）
codex mcp add isodesk -- "C:\path\to\IsoDesk\build\release\IsoDeskMcp.exe"

# 若只需纯无头后台模式（不显示小窗与托盘）：
codex mcp add isodesk -- "C:\path\to\IsoDesk\build\release\IsoDeskMcp.exe" --headless
```

### 2. Google Antigravity

在 `C:\Users\<用户名>\.gemini\config\mcp_config.json` 的 `mcpServers` 中添加：

```json
{
  "mcpServers": {
    "isodesk": {
      "command": "C:/path/to/IsoDesk/build/release/IsoDeskMcp.exe",
      "args": []
    }
  }
}
```

---

## MCP 工具列表（9 个）

| 工具名 | 说明 |
| :--- | :--- |
| `desktop_seat_ensure` | 启动或复用隔离桌面工位（默认切换至 `1920×1080`，支持 `resolution` 与 `mount_paths` 授权及祖先链非继承遍历兼容） |
| `desktop_seat_release` | 停止并彻底销毁当前隔离桌面会话、终止所有子进程并回收临时目录与祖先链权限 |
| `desktop_launch_app` | 在隔离桌面内启动 GUI 程序、游戏、浏览器或独立控制台窗口，校验 `cwd` 权限并返回解析后的路径、完整命令行、PID 与 HWND |
| `desktop_run_command` | 在隔离桌面会话内同步执行 PowerShell / CMD / 原生命令并捕获 `stdout`、`stderr`、`exit_code` 与耗时 |
| `desktop_manage_process` | 列举当前隔离会话内的活动进程（含内存与窗口标题），或按 `pid` / `process_name` 终止单个残留子进程树而无需销毁会话 |
| `desktop_observe` | 获取隔离桌面当前窗口列表、可交互 UIAutomation 元素（带 `[#id]` 锚点）及高清全彩截图（支持浏览器 CDP 与 OpenGL/LWJGL 帧缓冲直采） |
| `desktop_act_element` | 按 `[#id]` 锚点直接对目标控件执行 `click` / `set_value` / `toggle` / `scroll_down` 等零漂移语义操作 |
| `desktop_input` | 在隔离桌面内注入原生内核硬件队列键鼠事件（更新游戏防空闲 `AFK` 计时器且兼容传统控制台输入，绝不触碰宿主机物理鼠标） |
| `desktop_request_human_help` | 弹出无边框交互小窗请求人类协助（如扫码登录、验证码确认），人类点击完成后自动恢复并返回最新桌面快照 |
