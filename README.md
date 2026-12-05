# IsoDesk — Windows 隔离桌面 MCP 服务器（含轻量毛玻璃画中画接管）

**IsoDesk** 是一个零 WebView 开销、纯现代 C++23 编写的 **Windows 隔离桌面即 MCP（Desktop-as-MCP）** 工具。它利用 Windows 11 原生 `IsolationSession`（Microsoft Execution Containers）在 `< 1 秒` 内冷启动一个**拥有独立光标、独立焦点、独立临时账户安全边界**的后台桌面工位，让 OpenAI Codex、Antigravity、Claude Code 等 AI Agent 在后台操控浏览器和桌面 GUI 应用时**彻底告别抢占人类鼠标与键盘焦点**。

同时，IsoDesk 自带一个**不改动任何系统桌面图标与任务栏设置**的轻量级系统托盘宿主（`IsoDesk.exe`）与 `208 × 148 DIP` 毛玻璃画中画小窗（支持鼠标滚轮无级缩放与一键人工扫码/验证码接管），也支持 `--headless` 纯无头命令行运行。

---

## 核心特性

- **零抢占并行协同**：基于 Windows `IsolationSession` 原生会话级隔离（全版本 Windows 11 24H2/25H2 可用，含家庭版，免密码、免 UAC）。
- **轻量托盘 + 毛玻璃画中画（PiP）**：
  - 空闲 `0% CPU`，不隐藏桌面图标、不改任务栏设置；
  - 右下角 `208 × 148 DIP` 实时微缩画面，鼠标滚轮可随时在 `0.78x ~ 1.45x` 无级缩放；
  - AI 遇到登录二维码、2FA 或滑块确认时调用 `desktop_request_human_help`，自动弹出高清接管窗，人类点完点击 **「✓ 完成并交还 AI」** 即可无缝续跑。
- **支持 `--headless` 纯无头模式**：传入 `--headless` 参数即可完全不启动托盘与小窗进程，仅作为纯后台命令行 MCP 运行。
- **无头浏览器全彩直采与配置隔离**：自动解析 `msedge.exe` / `chrome.exe`，自动隔离 `--user-data-dir`（不与宿主机浏览器冲突），并通过本地回环 `DevToolsActivePort` + `WinHTTP` WebSocket 捕获无头会话中的高清全彩网页画面与完整 DOM UIAutomation 语义树。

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
# 默认模式（带右下角毛玻璃画中画小窗与人工接管）
codex mcp add isodesk -- "C:\Users\10116\Desktop\agent\IsoDesk\build\release\IsoDeskMcp.exe"

# 若只需纯无头后台模式（不显示小窗与托盘）：
codex mcp add isodesk -- "C:\Users\10116\Desktop\agent\IsoDesk\build\release\IsoDeskMcp.exe" --headless
```

### 2. Google Antigravity

在 `C:\Users\<用户名>\.gemini\config\mcp_config.json` 的 `mcpServers` 中添加：

```json
{
  "mcpServers": {
    "isodesk": {
      "command": "C:/Users/10116/Desktop/agent/IsoDesk/build/release/IsoDeskMcp.exe",
      "args": []
    }
  }
}
```

---

## MCP 工具列表（7 个）

| 工具名 | 说明 |
| :--- | :--- |
| `desktop_seat_ensure` | 启动或复用隔离桌面工位（支持 `mount_paths` 按需向隔离会话临时账户授予指定目录读写 ACL） |
| `desktop_seat_release` | 停止并彻底销毁当前隔离桌面会话、清理临时账户与挂载目录权限 |
| `desktop_launch_app` | 在隔离桌面内启动 GUI 程序或浏览器（自动为 Edge/Chrome/VS Code 注入独立 `--user-data-dir`） |
| `desktop_observe` | 获取隔离桌面当前窗口列表、剪枝后的可交互 UIAutomation 元素（带 `[#id]` 锚点）及可选 Set-of-Marks 截图 |
| `desktop_act_element` | 按 `[#id]` 锚点直接对目标控件执行 `click` / `set_value` / `toggle` / `scroll_down` 等零漂移语义操作 |
| `desktop_input` | 在隔离桌面内执行像素坐标点击、拖拽、滚轮、Unicode 文本输入与快捷键组合（绝不移动宿主机物理鼠标） |
| `desktop_request_human_help` | 弹出高清交互接管窗请求人类协助（如扫码登录、验证码确认），人类点击完成后自动恢复并返回最新桌面快照 |
