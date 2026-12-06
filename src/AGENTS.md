# AGENTS.md — `src/`（C++23 源码分层与模块边界约定）

> 本文件覆盖 `src/` 下全部头文件与实现文件，优先级高于根 `AGENTS.md`。

---

## 1. 横向分层与垂直子域布局

`src/` 按职责与操作系统依赖度切分为 7 个顶层目录，其中 `worker/` 内部按独立的操作系统秘密切分垂直能力子域：

```text
src/
├── app/                # 组合根：host_main / mcp_main / worker_main / guard_main（零业务逻辑）
├── ui/                 # 画中画交互层：仅依赖 PipController 窄接口、render、win32、core
├── render/             # 纯图形渲染层：D3D11 / D2D1 / DWrite / DComp 毛玻璃合成（零业务与 IPC 依赖）
├── host/               # 宿主机协调层：MXC FFI 运行时、ACL 账本、SeatBroker、工具目录与协作门控
├── worker/             # 隔离会话执行层：薄 RPC 路由 + 垂直能力子域
│   ├── display/        # 虚拟显示器物理分辨率切换与逻辑桌面视口（Logical Viewport）
│   ├── process/        # 数据驱动启动策略、同步管道命令执行、会话内进程树管理
│   ├── capture/        # 桌面合成管线与正交 WindowFrameProvider（GDI / CDP / SharedGL / WGC）
│   ├── uia/            # 窗口响应性快检、受控超时的 UIA 树采集与语义元素操作
│   └── input/          # 硬件输入队列（SendInput）与无头消息回退（PostMessage）统一注入
├── win32/              # 零业务语义的 Win32 系统原语：RAII 句柄、UTF-8、SDDL 管道、帧环映射、WIC 编解码
└── core/               # 纯 C++23 底座（零 OS/DirectX 头文件）：几何、错误、JSON、MCP 协议、ToolRegistry、UIA 纯剪枝、弹簧
```

---

## 2. 单向依赖铁律（由 `tests/arch_tests.cpp` 静态拦截）

层间 `#include` 与 CMake 链接方向严格单向向下，违反即测试红灯：

```text
app/* ──► { ui, render, host, worker/*, win32, core }
ui    ──► { render, win32, core }
render ──► { win32, core }
host  ──► { win32, core }
worker/rpc_engine ──► worker/{display, process, capture, uia, input} ──► { win32, core }
win32 ──► core
```

五条硬性红线：

1. **`core/` 绝对纯净**：`src/core/` 严禁 `#include` `<windows.h>`、任何 Win32/COM/DirectX/WinRT 头文件，以及任何上层目录头文件；`core/mcp` 不得出现任何具体桌面工具名称或业务 Schema。
2. **`win32/` 与 `render/` 零业务泄漏**：`src/win32/` 与 `src/render/` 严禁 `#include` `host/`、`worker/`、`ui/`、`app/`。
3. **`ui/` 与 `host/` 解耦**：`src/ui/` 通过 `ui/pip_controller.hpp` 声明的窄接口与宿主交互，严禁直接 `#include` `host/` 下的 Broker 或 MXC 实现头。
4. **`worker/` 垂直子域正交**：`display`、`process`、`capture`、`uia`、`input` 由 `worker/rpc_engine` 组合编排；避免子域之间形成环形 `#include`。
5. **禁建垃圾桶目录与命名空间**：`src/` 任意层级严禁出现 `common`、`shared`、`util`、`utils`、`helpers`、`misc` 目录或同名文件。

---

## 3. 命名与代码规范

- **统一命名空间**：全仓根命名空间统一为 `isodesk`（子空间 `isodesk::core`、`isodesk::win32`、`isodesk::render`、`isodesk::ui`、`isodesk::host`、`isodesk::worker`）；禁止残留历史 `peek` 命名。
- **标识符风格**：类型、结构体、枚举与成员函数用 `PascalCase`；局部变量、参数用 `snake_case`；私有成员变量以 `_` 结尾（如 `frame_ring_`）；编译期常量以 `k` 开头（如 `kMaxFrameWidth`）；宏统一以 `ISODESK_` 开头。
- **头文件最小包含**：`.hpp` 只 `#include` 签名必需的最小头，能前置声明或放入 `.cpp` 的 COM/WinRT 重量级头（如 `<winrt/Windows.Graphics.Capture.h>`）一律留在 `.cpp` 内部。
- **单文件规模控制**：单个 `.cpp` 聚焦单一变化秘密；当文件超过 500 行且出现第二个独立变化原因时，按职责边界拆分，不堆砌全能类。

---

## 4. 资源所有权、并发与错误边界

- **100% RAII 托管系统资源**：所有 `HANDLE`、`HICON`、`HBITMAP`、`HMENU`、`HDC`、`HInternet`、COM 接口指针与共享内存映射视图必须由 RAII 包装器持有；严禁裸调 `CloseHandle` / `Release` 跨越异常或提前 `return` 分支。
- **错误转换在边界完成**：底层 `HRESULT` 与 `GetLastError()` 在 `win32/`、`render/`、`host/` 边界通过 `HrToError` / `LastWin32Error` 转为 `core::Error`（`core::Result<T>` / `core::Status`）；MCP 工具层将失败统一转为结构化 `McpToolCallResult{is_error=true, ...}`，绝不向跨进程管道或 `stdio` 抛出未捕获 C++ 异常。
- **跨进程共享内存顺序**：读写 `frame_ring.bin` 与 `gl_frame.bin` 时，写端必须先写像素与尺寸元数据、执行内存屏障（`MemoryBarrier` / `InterlockedIncrement64`），最后推进序号；读端先校验序号与尺寸边界再拷贝。
- **UI 与后台流非阻塞锁纪律**：Worker 内画中画后台刷帧线程获取引擎互斥锁必须使用 `std::try_to_lock`，绝不排队阻塞来自 AI 的同步 RPC 调用；窗口跨进程调用（`PrintWindow` / UIA）前必须先通过短超时响应性探活。
