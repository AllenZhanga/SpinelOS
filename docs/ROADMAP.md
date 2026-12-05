# SpinelOS 演进路线图 (`ROADMAP`)

> **当前优先级（2026-12-06）**：先审查[系统助手：持久化沙箱执行方案与 24 人时验证](SYSTEM_ASSISTANT_PLAN.md)，本轮不开发。下文是此前方向储备，不作为已实现清单或并行开发授权；其中时间、覆盖率和“可逆”等目标尚未由本轮试验证明。当前不做登录态复制、主桌面多 seat、长期记忆及 OTA。

> **愿景定位**：将 SpinelOS 打造成面向 Agent 时代的 **下一代可逆桌面操作系统宿主（Office + Game + AI-Native OS Host）** —— 不靠塞入聊天侧边栏“装饰 AI”，而是通过 **「按需瞬间生成的瞬态界面（Ephemeral / Generative UI）」** 与 **「以异步监督与拍板为核心的人机交互转移」**，让普通桌面真正具备执行力、隔离安全性与零恐惧后悔药。

> 当前底座架构审计、接入规范与视觉标准见 [ARCHITECTURE_AUDIT.md](ARCHITECTURE_AUDIT.md)、[AI_OS_PLAN.md](AI_OS_PLAN.md)、[AI_OS_GUIDE.md](AI_OS_GUIDE.md) 与 [UI_SPEC.md](UI_SPEC.md)。（历史重构步骤均已落地并封存，本路线图聚焦 2026-12 起的新一阶段产品与技术演进。）

---

## 一、已有底座：为何 SpinelOS 天生适合这条路线

SpinelOS 目前已完成面向 Agent 宿主的工程基建，正好构成演进的最小完整闭环：

1. **双进程内存隔离的桌面原生壳层**
   - `spinel-shell`（纯 `GTK4 + Cairo + gtk4-layer-shell`，`SPINEL_HAS_WEBKIT=0`）：低内存常驻，负责顶栏、Dock、工作区、启动器、`Alt+Tab` 切换器与 **Agent 灵动岛**。
   - `spinel-webui`（`SPINEL_HAS_WEBKIT=1`）：按需拉起的 WebKitGTK6 宿主进程，关闭窗口即销毁并释放内存。**这一机制是实现 Ephemeral UI 的天然运行时。**
   - 原生办公与工具套件：`spinel-files`（原生 `GtkListView`/异步扫描 + D-Bus FileManager1）、`spinel-terminal`（GTK4 + VTE4）、自研 Wayland 中文输入法 `spinel-ime`。
2. **开放 OS-Host 原语与安全边界**
   - `agent_bus`（`AF_UNIX` 仲裁总线）、`agent_tracker`（三源会话感知）、`task_inbox`（原生任务流转）、`agent_perms`（Tier 0–3 分级权限与 `mcp_audit.log` 审计）。
   - `spinel-os-mcp`（开放给 Antigravity、Codex、Claude Code、Gemini CLI 等主流 Agent 的标准 MCP 宿主网关）与 `spinel-agent-ctl`。
   - 系统兜底能力：Btrfs Snapper 快照回滚、`spinel-sandbox` 平行桌面（支持 PiP 画中画接管）与 Cloud Relay 跨端中继。

---

## 二、核心演进范式

| 维度 | 传统桌面 / 第一代 AI Copilot | SpinelOS 下一阶段目标 |
| :--- | :--- | :--- |
| **UI 形态** | 所有功能都必须预先开发、安装一个永久占据图标的静态 App | **按需瞬间生成（Ephemeral UI）**：80% 低频、一次性、组合型任务当场生出原生风交互面板，**拍板即用、用完即焚** |
| **人机分工** | 人在浏览器、终端、设置、文件管理器间充当“人肉剪贴板搬运工” | **交互重心转移（异步空管塔）**：Agent 在后台平行试错，人只在关键决策点与最终 Diff 验收卡前花 5 秒拍板 |
| **试错代价** | 改坏配置、装脏依赖、误删文件需要手动排雷 | **可逆事务闭环**：高危改动前自动留检查点或进沙箱，改完先看对照与 Diff，支持一键撤销/回滚 |
| **算力协同** | 本地推理服务与 3A 游戏/图形工具抢占显存与 CPU | **算力一线调度**：游戏/全屏创作时显存自动让路，重型任务无感接力至桌面主力卡或远端节点 |

---

## 三、三大核心落地场景（Killer Workflows）

### 场景 1：异步监督与「结构化 Diff 验收卡」
- **痛点**：Coding / 运维 Agent 在后台改完配置、补完测试、拉起服务后，往往只在终端里输出几屏纯文本，用户仍需要手动切回 Terminal/IDE 逐个核对并敲命令重启服务。
- **SpinelOS 体验**：
  - 任务完成或卡在设计选型时，顶栏 **灵动岛** 轻量提示；点击直接呼出一张由 `spinel-webui` 瞬间渲染的 **结构化验收卡**：
    - 一眼看懂的改动摘要 + 关键配置文件/代码 **Diff 折叠对比** + 改动前后的应用/网页 **自动截图对照**；
    - 涉及的 systemd 服务重启复选框 + 「先创建系统快照」开关；
    - 底部明确拍板按钮：**[应用并重启]** / **[在平行沙箱试跑]** / **[丢弃本次改动]**。
  - 用户 5 秒完成批阅，窗口自动关闭释放资源。

### 场景 2：「算力 + 游戏」现场诊断与动态调优面板
- **痛点**：游戏启动掉帧、Proton 兼容异常或后台容器/本地大模型悄悄吃满显存时，用户需要在监视器、日志查看器、游戏中心设置与终端之间反复横跳。
- **SpinelOS 体验**：
  - 在启动器输入或触发诊断意图（如“分析当前游戏掉帧并给出调优方案”）；
  - Agent 调用只读 MCP 工具采集 CPU/GPU 温度、各核心负载、显存分布、`journalctl` 与 MangoHud 数据后，**现场拼出一张“专属本次问题的诊断与调节卡”**：
    - 高亮指出根因（例如：后台 `ollama` / 容器占用 6.4 GiB 显存，或磁盘处于受限电源策略）；
    - 直接内嵌动态生成的可操作控件（**[临时冻结推理服务释放显存]** 开关、FPS/FSR 推荐档位滑块、一键测试入口）。
  - 确认生效后卡片消散，显存腾空，不留下任何冗余设置页面。

### 场景 3：`spinel-files` 里的「零 App 批处理预览台」
- **痛点**：高频杂活（“把这批照片按拍摄月份重命名归档并压成 WebP”、“从十几份 PDF 发票提取金额导出 CSV”、“清理占满根分区的构建缓存”）既不值得装重型客户端，硬敲脚本又容易手滑覆盖原文件。
- **SpinelOS 体验**：
  - 在 `spinel-files` 中框选文件/目录 → 右键或热键触发意图描述；
  - 系统不盲目直接改写磁盘，而是瞬间拉起 **批处理预览台**：左侧展示真实的 `原路径 → 目标路径` 对照表、体积变化预估与冲突提示，上方提供可实时微调的规则滑块/开关；
  - 确认后后台高速执行，并在完成条上保留可即时恢复的 **事务级撤销（Undo）** 保障。

---

## 四、分阶段实施路线（Phase 1 → Phase 4）

### Phase 1：Ephemeral Surface Engine & 意图路由闭环（`已落地首版` · 持续深化）

> **目标**：让系统内置 Intent Engine 与所有外部 Agent 通过统一、安全、白名单化的声明式协议，按需弹出瞬态交互卡片并拿回用户决策。

1. **`?mode=surface` 声明式渲染宿主页与 Schema 安全解析（已实现）**
   - 基于 `surface_spec.hpp/.cpp`、`surface.js` 与 `spinel-webui?mode=surface` 落地 Stage A 白名单积木块（`summary`、`kv_metrics`、`diff`、`table_preview`、`image_compare`、`controls`、`note` + 安全白名单动作 + 管理员令牌校验），关闭/提交即销毁 WebKitGTK6 窗口。
2. **打通 `agent_bus` + `spinel-os-mcp` 瞬态交互协议（已实现）**
   - `spinel-os-mcp` 新增第 19 号工具 `ui_present_surface`，通过 `agent_bus`（`ui.present_surface` / `surface.resolve`）与 `agent_island` 勾连唤醒，支持阻塞等待用户填表/选定并纳入 `spinel-tests` 单测。
3. **内置小而精 Intent Engine（外部大模型 API + 声明式技能，已实现首版）**
   - 新增 `intent_engine.hpp/.cpp` 与 `desktop/skills/*.json`（`system-diagnose` / `desktop-finder` / `files-batch-plan`），原生对接 DeepSeek / OpenAI 兼容接口（凭据独立 `0600` 存储于 `ai_secret.conf`，`doctor_report` 自动脱敏 `sk-...`），并内置带路径安全护栏与 `$XDG_RUNTIME_DIR/spinelos/undo/` 原子回滚的批处理执行器；复杂需求通过 `handoff` 无缝交接给外部强力 Agent。
4. **架构红线**
   - 严守 **`spinel-shell` 零 WebKitGTK / 零 `libcurl`** 约束；所有 HTTP 路由与瞬态 UI 渲染完全隔离在按需拉起的 `spinel-webui` 中。

---

### Phase 2：人机交互重心迁移（高频入口与“异步空管塔”）

> **目标**：消除跨窗口复制粘贴，把“派发意图”和“验收结果”缝进日常桌面肌肉记忆。

1. **`Alt+Space` 启动器双模演进（`已接入 AI 直达`）**
   - 优先保留零延迟本地应用/设置/窗口检索；输入 `? <意图>`、`ai <意图>` 或无本地匹配时，已支持一键直达 `intent:ask:`（通过 DeepSeek / 声明式技能实时生成瞬态操作卡）或 `intent:handoff:`（打包写入 `Task Inbox` 转交外部强力 Agent），后续继续增强当前终端/文件管理器精准选区上下文挂载。
2. **顶栏「Agent 灵动岛」升级为“异步决策收件箱”**
   - 从纯状态展示进化为任务批阅中枢：多 Agent 并发任务产生的待验收 Ephemeral Surface 卡片、Tier 3 高危授权申请统一在灵动岛排队收敛，点击任意待办直接弹卡批阅，平时保持极简收起不抢焦点。
3. **一键“打包现场”（Context Capture）深度联动**
   - 打通 `spinel-files`（当前选中文件路径列表）、`spinel-terminal`（当前工作目录 + 最近失败命令与最后 80 行输出）与 `window_tracker`（活跃窗口标题/工作区/选区截屏），实现一键无损喂给指定任务（敏感凭据自动脱敏）。

---

### Phase 3：可逆操作系统（Reversible OS）事务体验闭环

> **目标**：让用户敢于把复杂操作放手交给后台，把“撤销”变成全系统一等公民。

1. **Btrfs + 文件事务双轨撤销**
   - Btrfs 根目录环境：Surface 卡片应用系统级变更或 Tier 3 高危执行前，默认勾选并自动关联 `snapshot_checkpoint`，卡片结果页直出回滚入口；
   - `spinel-files` 与通用分区（`ext4` / `ntfs` / `exfat`）：批处理改名、移动、归档自动记录轻量事务日志，执行完成横幅内置一键恢复（Undo）。
2. **「平行试错沙箱」一键合入（Merge-Back）工作流**
   - 在 `spinel-sandbox` 隔离空间里完成依赖安装、网页操作或脚本构建后，提供结构化产物对比与可控导出清单，确认干净后再签发合入宿主机目标目录。

---

### Phase 4：端云算力自由调度与协同生态扩展

> **目标**：充分释放外部强算力大模型、本机独显（Game / 创作）与跨设备接力能力，不把有限 VRAM 消耗在常驻本地小模型上。

1. **云端意图引擎 + 硬件让路协同**
   - 默认通过外部大模型 API（DeepSeek 等）驱动语义检索、系统诊断与方案编译，保持零本地显存/磁盘包袱；对用户自行启用的重型局部推理服务（如 `spinel-vllm` / `ollama`），在 `GameMode` 启动时依然严格执行 `vram_yield` 让出显存。
2. **Cloud Relay 轻量化“随身决策卡片”**
   - 重型编译、本地大模型与自动化沙箱保留在家里高配置主力机运行；出门在轻量笔记本或掌机端只需通过 Cloud Relay 接收几十 KB 的 **Ephemeral Surface 验收/审批卡** 与按需 `spinel-sandbox` 画面，做到“算力留在家里，拍板随时随地”。
3. **沙箱化可交互微部件（Generative Micro-Widget）**
   - 在 `Stage A` 声明式 Schema 稳定后，为复杂图表、日志时间线诊断、临时数据交互可视化开放受限的沙箱微画布能力（无直接宿主机文件系统/Shell 权限，全部副作用仍经过审计总线）。

---

## 五、明确的非目标（Architecture Non-Goals）

为防止架构漂移与维护失控，SpinelOS 演进期间**坚持不做**以下事项：
- **不自研闭源/全能大模型或重复造 Agent 推理框架**：永远只做商业与开源顶尖 Agent 的最佳开放 OS 宿主（MCP + CLI + Bus）。
- **不在 `spinel-shell` 引入 WebKitGTK 或重型运行库**：常驻桌面壳必须保持毫秒响应与极低常驻内存。
- **不让未经声明与审计的 AI 生成代码直接以宿主权限执行**：任何自动化动作必须经过结构化边界、`agent_perms` 分级闸门与可追溯审计日志。
- **不为了炫技把传统高效应用替换为慢吞吞的聊天框**：启动器秒开、文件管理器列表、终端、游戏中心依然坚持原生高性能直达。
