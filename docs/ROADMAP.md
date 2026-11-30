# Spinel OS 演进路线图与架构重构规划

> 当前架构审计与迭代验收以 [ARCHITECTURE_AUDIT.md](ARCHITECTURE_AUDIT.md) 为准。以下保留历史规划；历史基线不代表当前默认后端。

> **2026-11-30 AI 方向更新**：自研模型无关的工作助理与 Agent 框架，第一版去掉长期记忆、行为学习和用户画像；当前范围与验收以 [AGENT_FRAMEWORK_PLAN.md](AGENT_FRAMEWORK_PLAN.md) 为准。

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

## 第三步：模型无关的工作助理与 Agent 框架

用户将事项交给统一工作助理，由其规划、选择模型／专业 Agent／工具、执行并验证结果。第一优先级是专业 Agent 的可靠派单、跟进、协调和交付管理；开发任务可作为首个验收题，任务核心保持领域无关。优先复用专业执行器的能力，不以自建办公／文件工具全集为前置条件，不扩建开发 IDE。模型与执行器可替换；具体后端需单独验证能力，不绑定品牌。首版只保留当前对话和任务执行所需记录，不做长期记忆或行为学习。

已有 `agent_tracker`、`task_inbox`、权限审计、MCP、进程任务及沙箱作为复用候选；不将这些底座视为完整调度器。历史 OS 原语方案见 [AI_OS_PLAN.md](AI_OS_PLAN.md)，现有使用说明见 [AI_OS_GUIDE.md](AI_OS_GUIDE.md)。

1. **阶段 A：无头框架与协议**：先确定状态所有权、Agent 循环与三类适配接口，以替身验证错误、预算、取消、恢复核对和副作用不重复执行。
2. **阶段 B：首个真实闭环**：接入一个真实规划模型和一个专业 Agent，验收派单、运行中补充、问题转交、阻塞／失败、取消能力、断连核对和交付证据，不止于拉起进程。
3. **阶段 C：多执行器协调与任务台**：接入第二个真实专业 Agent，加入能力路由、依赖、受限并发、执行→审查→修正交接及桌面查看／接管；关闭界面不重派任务或丢执行状态。
4. **阶段 D：日常软件扩展**：按具体应用逐项接入 API／CLI／MCP 或界面自动化，记录支持环境、权限和实机验收，不承诺首版操作任意软件。

完整范围、架构边界和验收门槛见 [AGENT_FRAMEWORK_PLAN.md](AGENT_FRAMEWORK_PLAN.md)。该框架尚待开发；保持 Shell 轻量、输入法独立、现有按钮布局与 Ctrl+V，OTA 继续暂缓。

并行设计的公共能力见 [DYNAMIC_UI_PLAN.md](DYNAMIC_UI_PLAN.md)：OS、CLI 与 MCP 调用者可按需生成、更新和销毁临时界面，收取结构化交互；独立于主助理和模型。先做原生组件描述与独立 OS 窗口，再按客户端支持验证富内容／内嵌；在阶段 B 协议稳定后接入，不阻塞首个专业 Agent 委托。
