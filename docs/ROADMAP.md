# Spinel OS 演进路线图与架构重构规划

> 当前架构审计与迭代验收以 [ARCHITECTURE_AUDIT.md](ARCHITECTURE_AUDIT.md) 为准。以下保留历史规划；历史基线不代表当前默认后端。

> **2026-12-01 AI 方向更新**：先做 Node.js＋TypeScript 的独立调度软件，模型无关、与 SpinelOS 松耦合，GUI／沙箱桌面为一级接入方式。先完成方案审查和用户确认，再开发；入口见 [AGENT_FRAMEWORK_PLAN.md](AGENT_FRAMEWORK_PLAN.md)。

> **定位目标**：将 Spinel OS 从“轻量级 Wayland 桌面发行版（Alpha）”演进为可长期作为日常主力的 **Office（办公） + AI（Coding & AI Agent OS） + Game（游戏）三合一桌面操作系统**。

---

## 现状审计摘要（2026-11-25 基线）

- **优势保留**：
  - 双进程低内存桌面架构：`labwc`（`wlroots`）+ 纯原生 GTK4/Cairo 常驻外壳 `spinel-shell` + 按需拉起的 WebKitGTK6 `spinel-webui` + 自研多标签终端 `spinel-terminal`。
  - 系统工程底座完善：ArchISO + `[multilib]`、AMD / Intel / `nvidia-open` 驱动、DRM/Pixman/Safe Graphics 兜底、`spinel-install`（Btrfs `@`/`@home`/`@snapshots` + 双系统）、`fcitx5`、代理环境变量透传、Polkit / XDG Portals、`spinel-doctor` 体检与 `spinel-tests` 单元测试。
- **需要优先解决的技术债**：
  - 核心模块“上帝文件”偏大（重构前 `native_shell.cpp` 约 4,165 行、`system_control.cpp` 约 3,169 行、`app.js` 约 2,724 行），后续接入办公托盘、Agent 总线和本地推理控制会急剧增加耦合度。
  - IPC 仍依赖长串联 `if/else if` 字符串匹配与换行拼参数，缺少结构化请求/响应与可复用的指令注册表。
  - 办公（系统托盘 SNI、Office/PDF/打印栈）与 AI Agent 底座（容器沙箱、受控系统能力 API/MCP、GPU 显存仲裁）尚待建设。

---

## 第一步：模块化拆分与结构化 IPC（工程地基 · 已完成）

1. **拆分 `system_control` 到 `desktop/src/sys/` 按域聚合**
   - `sys/network.cpp`、`sys/display_input.cpp`、`sys/audio_power.cpp`、`sys/devices.cpp`、`sys/doctor_logs.cpp`。
2. **拆分 `native_shell` 到 `desktop/src/shell/` 原生壳层模块**
   - `shell/shell_core.cpp`、`shell/top_bar.cpp`、`shell/sni_tray.cpp`、`shell/desktop_monitors.cpp`、`shell/dock.cpp`、`shell/overlays.cpp`、`shell/sandbox_pip.cpp`。
3. **升级 IPC 路由与拆分前端 UI JS 模块**
   - 引入 `ipc_router.hpp` / `ipc_router.cpp` JSON-RPC 分发表（`{"id", "method", "params"}` + legacy fallback）并纳入 `spinel-tests` 单测。
   - 拆分 `desktop/ui/js/` 模块（`bridge.js`、`games_store.js`、`settings.js`、`installer_welcome.js`）。

---

## 第二步：主力办公与日常桌面底座补齐（主干已落地，持续微调）

1. **桌面系统托盘（StatusNotifierItem / SNI）**
   - 已在 `shell/sni_tray.cpp` 与顶栏实现 D-Bus `org.kde.StatusNotifierWatcher` / Host、`DBusMenu`（勾选/单选/子菜单）与 `NeedsAttention` 徽标。
2. **应用中心与游戏中心拆分 + 办公套件**
   - 独立 **「Spinel 应用中心」**（专属 Logo、应用市场 + 我的应用启动台）与 **「Spinel 游戏中心」**（Steam 游戏库 + 单游戏调优 + 缓存清理）。
   - 应用中心覆盖 LibreOffice、Papers PDF、Xournal++ PDF 批注、CUPS + PDF 虚拟打印、Obsidian、Thunderbird 邮件日程及原生浏览器。
3. **多工作区与窗口生产力**
   - 顶栏工作区指示与滚轮/快捷键切换（`Super + 1~4` / `Super + Shift + 1~4` / `Ctrl + Alt + ←/→`），`Alt+Tab` 窗口切换器支持直接 `Delete` 关窗，顶栏动态窗口控制菜单。
4. **Spinel 自研输入法**
   - 按 [IME_PLAN.md](IME_PLAN.md) 依次推进转换核心、词库存储与学习、Wayland 服务、应用兼容及日用验收。当前已切换为默认自研输入服务，支持简全混拼和单词级中英候选；支持与验收范围见输入法文档。

---

## 第三步：独立 Agent 调度软件与技术审查

先推进路线 A：主助理组织专业 Agent 完成工作，目标接入 Codex 与 Google Antigravity。支持经核实的 GUI 或正式协议通道，不把后台接口作为唯一入口；优先用 SpinelOS 现有沙箱桌面减少对主桌面的干扰，通用核心通过平台适配使用它。

已确认 Node.js＋TypeScript。技术设计采用独立服务、SQLite 数据库 Worker、HTTP／SSE 和明确的模型／执行器契约，首版无长期个人记忆。当前阶段只审查 [技术设计](AGENT_TECHNICAL_DESIGN.md)、[执行协议](AGENT_EXECUTION_PROTOCOL.md)、[接入核实](AGENT_INTEGRATIONS.md) 与 [审查记录](AGENT_DESIGN_REVIEW.md)，用户确认后才进入编码。

后续按 M1 独立核心、M2 沙箱 GUI／Codex、M3 双 Agent、M4 任务台和 UI 扩展推进，门槛见 [产品计划](AGENT_FRAMEWORK_PLAN.md)。Google 个人账户的自动调度适用条件未确认；不能用 GUI、ACP 或其他产品替换来假定门槛已通过。

[动态界面计划](DYNAMIC_UI_PLAN.md) 保留为后续公共能力；首版不要求扩建办公工具、任意应用自动化或多沙箱并发。现有沙箱先按单桌面输入串行验证。对照普通软件、软件加等价系统配置与 SpinelOS 开箱整合，核对输入隔离、恢复和维护成本，之后再决定 OS 集成范围。

保持 Shell 轻量、自研输入法、当前按钮布局与 Ctrl+V；OTA 继续暂缓。历史 OS 原语方案见 [AI_OS_PLAN.md](AI_OS_PLAN.md)，已有命令见 [AI_OS_GUIDE.md](AI_OS_GUIDE.md)，不将其视作新调度器已实现。
