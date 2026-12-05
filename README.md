# IsoDesk

**IsoDesk** 是一个面向 Windows 11 的 **AI 专属后台隔离桌面（MCP 服务器）**。

它为 OpenAI Codex、Google Antigravity、Claude Code、Cursor 等支持 MCP 协议的 AI 助手提供一个独立的后台桌面环境：AI 在后台操控浏览器、桌面软件、命令行和游戏时**不会抢占你的鼠标指针与键盘焦点**；同时你可以通过屏幕右下角的无边框画中画小窗实时查看 AI 的一举一动，并随时暂停或手动接管。

---

## 功能特性

- **后台运行，绝不抢占键鼠**：AI 拥有独立的鼠标光标与窗口焦点，你在主桌面上写代码、浏览网页或玩游戏完全不受打扰。
- **无边框画中画实时小窗**：AI 启动桌面后自动在右下角弹出实时预览小窗，鼠标移开时自动隐藏所有按钮与顶栏；不修改系统桌面图标或任务栏设置，空闲时 `0% CPU` 占用。
- **随时暂停 AI 与人工扫码接管**：支持随时放大查看画面；点击 **`⏸ 暂停 AI`** 即可挂起 AI 的下一步操作，直接由人工在小窗内点击和输入（如扫码登录、填写验证码），处理完毕点击恢复即可无缝交还 AI。
- **默认隔离，按需挂载目录**：AI 运行在独立的临时环境中，默认无法读写你的个人文件夹；仅对显式授权的工作目录开放访问，会话结束后自动清理。
- **多类型应用支持**：支持主流浏览器（Edge / Chrome 自动使用独立配置，不与本机已打开的浏览器冲突）、常规桌面软件、命令行脚本以及 Minecraft 等 OpenGL 3D 应用。
- **免虚拟机开箱即用**：支持 Windows 11（24H2 / 25H2，含家庭版），冷启动小于 `1 秒`，无需配置虚拟机、无需输入系统密码、无需管理员弹窗；也支持 `--headless` 纯后台无界面模式。

---

## 快速开始

### 1. 环境要求与构建

- **系统**：Windows 11 24H2 / 25H2（64 位，家庭版 / 专业版均可）
- **构建工具**：Visual Studio 2022（勾选 *使用 C++ 的桌面开发* 与 Windows 11 SDK `10.0.26100.0+`）、CMake `3.25+`、Ninja

在 `x64 Native Tools Command Prompt for VS 2022` 中执行：

```powershell
cmake --preset release
cmake --build --preset release
ctest --preset release --output-on-failure
```

编译产物位于 `build/release/` 目录（保持同目录存放即可，无需额外安装）：
- `IsoDeskMcp.exe`：配置到 AI 客户端中的 MCP 服务入口
- `IsoDesk.exe`：系统托盘与右下角画中画小窗程序（由 `IsoDeskMcp.exe` 自动拉起，无需手动启动）

---

### 2. 接入 AI 客户端

#### OpenAI Codex

```powershell
# 默认模式（带右下角实时画中画小窗与人工接管）
codex mcp add isodesk -- "C:\path\to\IsoDesk\build\release\IsoDeskMcp.exe"

# 纯无头后台模式（不显示小窗与系统托盘图标）
codex mcp add isodesk -- "C:\path\to\IsoDesk\build\release\IsoDeskMcp.exe" --headless
```

#### Google Antigravity / Claude Desktop / Cursor

在对应客户端的 MCP 配置文件中添加 `isodesk`：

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

> 如需纯后台无界面运行，将 `"args"` 设为 `["--headless"]` 即可。

---

### 3. 画中画小窗与托盘操作指南

当 AI 开始使用隔离桌面时，屏幕右下角会自动浮现画中画小窗：

| 操作 | 说明 |
| :--- | :--- |
| **移动小窗** | 小窗模式下按住画面任意位置拖动；放大模式下按住顶部栏拖动 |
| **滚轮缩放** | 在小窗模式下滚动鼠标滚轮，可无级调节小窗大小 |
| **放大 / 小窗** | 双击小窗，或鼠标悬停后点击右上角 **`放大` / `小窗`** 切换视图尺寸 |
| **人工点击与输入** | 切换至**放大**视图后，直接在画面内单击、双击、右键、滚轮或按键即可操作后台应用 |
| **`⏸ 暂停 AI` / `▶ 恢复 AI`** | 放大视图下点击可随时暂停 AI 操作，由人工独占操作界面，完成后点击恢复 |
| **`✓ 完成继续`** | 当 AI 主动请求人工协助（如登录认证）时出现，人工操作完毕点击即可通知 AI 继续 |
| **`—`（最小化）** | 暂时隐藏小窗（点击系统托盘中的 IsoDesk 图标可随时重新呼出） |
| **`×`（关闭）** | 立即停止并销毁当前后台隔离桌面及其中运行的所有程序 |

---

### 4. MCP 工具一览

接入后，AI 可自动调用以下 9 个桌面工具：

| 工具名 | 用途 |
| :--- | :--- |
| `desktop_seat_ensure` | 启动或复用后台隔离桌面（可指定分辨率如 `1920x1080`，以及授权访问的本地目录列表 `mount_paths`） |
| `desktop_seat_release` | 停止并销毁当前隔离桌面，关闭内部所有进程并回收目录访问权限 |
| `desktop_launch_app` | 在隔离桌面内启动应用程序、浏览器、游戏或控制台窗口 |
| `desktop_run_command` | 在隔离桌面内执行 PowerShell / CMD 命令并获取输出与退出码 |
| `desktop_manage_process` | 查看隔离桌面内正在运行的进程列表，或按名称 / PID 结束指定进程 |
| `desktop_observe` | 获取当前桌面窗口列表、可交互界面元素（带 `[#id]` 编号）及实时屏幕截图 |
| `desktop_act_element` | 按 `[#id]` 编号直接对界面按钮、输入框、列表项执行点击、输入或滚动 |
| `desktop_input` | 在隔离桌面内按坐标发送原生鼠标点击、拖拽、滚轮或键盘快捷键 |
| `desktop_request_human_help` | 自动弹出放大窗口提示人类协助处理（如扫码、验证码），等待人类点击完成后继续 |

---

## 技术文档

关于本项目的底层隔离机制、无头会话画面采集原理、跨沙盒通信设计以及自定义 OpenGL 程序帧接入说明，请参阅：

- [架构设计与底层原理说明 (`docs/architecture.md`)](./docs/architecture.md)
