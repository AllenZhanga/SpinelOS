# Spinel AI OS 操作与验证手册 (`AI_OS_GUIDE`)

> 系统助手的新执行闭环仍是[待审查方案](SYSTEM_ASSISTANT_PLAN.md)，不属于下述现有工具能力。尤其不要把启动沙箱、PiP 人工输入或通用 MCP 权限等同于已具备框架派单、任务级桌面控制及强接管。

本手册面向 SpinelOS 用户与开发者，说明如何管理 **AI Agent 会话感知、灵动岛、Task Inbox、`spinel-os-mcp`、分级权限审计、GameMode 显存协同与远程连续性**，以及如何通过 `spinel-agent-ctl doctor` 快速自检整条链路。

---

## 一、图形化管理入口

1. **顶栏「灵动岛」胶囊**（位于顶栏右侧系统图标栏旁）
   - **状态显示**：
     - `◆ AI`：空闲待命
     - `● Agent` / `● N 运行中`：正在运行的 Coding Agent（自动来自 `/proc` 探针、`spinel-agent-ctl` 上报或 `spinel-os-mcp`）
     - `⚠ N 待确认`：存在 `waiting_user` 会话或 **Tier 3 交互审批请求**
     - 状态跃迁至完成/失败/待确认时，胶囊会横向展宽约 3.8 秒显示结论摘要。
   - **点击展开浮窗**：
     1. **待人工审批卡片（Tier 3）**：支持 **[允许]**、**[快照后允许]**（自动先创建 Btrfs 保护点再放行）、**[沙箱]**、**[拒绝]**。
     2. **活动 AI 会话**：点击普通会话直接跳转到对应工作区与窗口；点击沙箱会话直接弹出 `spinel-sandbox` 画中画接管。
     3. **底部快捷操作栏**：提供 **[复制当前现场]**（打包当前窗口/工作区与剪贴板）与 **[权限与审计]** 入口。

2. **系统设置 →「权限与安全」**（按 3 个独立子页签分组展示）
   - **AI Agent 权限与意图引擎**：
     - 配置 **内置意图引擎 (DeepSeek API)**：选择 DeepSeek Chat / Reasoner 或自定义 OpenAI 兼容端点、填入 `0600` 私有存储的 API Key、查看已加载的声明式技能（`system-diagnose` / `desktop-finder` / `files-batch-plan`），并支持点击 **「测试瞬态卡片预览」** 立即验看 `?mode=surface`。
     - 分项切换 Tier 0–2 开关与 **Tier 3 审批策略**（`ask` / `allow` / `deny`）、一键写入/复制 **Antigravity / Codex / Claude Code / DeepSeekHarness / Gemini CLI** 的 `spinel-os-mcp` 配置，以及快捷跳转至审计日志。
   - **平行沙箱桌面**：控制沙箱启停、网络/剪贴板开关、持久化目录与自启应用白名单。
   - **系统与软件授权**：管理管理员密码弹窗 (Polkit)、XDG 隐私弹窗记录与第三方应用权限。

3. **`Alt + Space` 全局启动器 → 瞬态卡片直达**
   - 输入 `? <自然语言需求>`、`ai <需求>` 或当本地应用无精准匹配时，直接触发 `intent:ask:`（调用 DeepSeek / 声明式技能实时生成 `?mode=surface` 卡片）或 `intent:handoff:`（转交外部强力 Agent 写入 Task Inbox）。

4. **系统监视器 →「系统日志」→「AI / MCP 审计」**
   - 实时查看或清空 `~/.local/state/spinelos/mcp_audit.log` 审计记录（包含每次能力调用来源、动作与裁决）。

---

## 二、常用配置文件与运行状态路径

| 用途 | 路径 | 说明 |
| :--- | :--- | :--- |
| 权限配置文件 | `~/.config/spinelos/agent_perms.conf` | Tier 0–3 开关、`vram_yield_on_gamemode` |
| Task Inbox 存储 | `~/.local/share/spinelos/tasks.json` | `backlog → in_progress → review → done` 持久化 |
| MCP 审计日志 | `~/.local/state/spinelos/mcp_audit.log` | 每次能力调用来源、动作、裁决、时间 |
| `AF_UNIX` 调度总线 | `$XDG_RUNTIME_DIR/spinelos/agent.sock` | `spinel-shell` 常驻暴露的权限仲裁通道 |
| 会话 Drop-in 目录 | `$XDG_RUNTIME_DIR/spinelos/agents/*.json` | 各 Agent / `wrap` 写入的实时状态文件 |
| 无头截图暂存 | `$XDG_RUNTIME_DIR/spinelos/captures/` | `screenshot_capture` 输出 PNG（自动保留最近 20 张） |
| 意图引擎配置 | `~/.config/spinelos/ai_engine.conf` | DeepSeek / OpenAI 兼容端点、模型与启停开关 |
| AI 引导状态 | `~/.config/spinelos/ai_guide_dismissed` | 未配置密钥且未点击「不再显示」时登录后自动弹出 `?mode=guide` |
| API 私有凭证 | `~/.config/spinelos/ai_secret.conf` | `0600` 权限单独存放 API Key，不进入日志/Doctor 遥测 |
| 声明式意图技能 | `~/.config/spinelos/skills/*.json` / `/usr/share/spinel-shell/skills/*.json` | 数据驱动技能定义（诊断 / 查找 / 安全批处理计划） |
| 瞬态界面载荷 | `$XDG_RUNTIME_DIR/spinelos/surfaces/*.json` | `0600` 临时声明式 UI 规格，关闭或提交后立即清理 |
| 批处理撤销记录 | `$XDG_RUNTIME_DIR/spinelos/undo/*.json` | 结构化文件重命名/移动事务清单，支持一键恢复 |

---

## 三、一键自检 (`spinel-agent-ctl doctor`)

部署到桌面后，在终端直接执行：

```bash
spinel-agent-ctl doctor
```

或输出 JSON 格式供脚本消费：

```bash
spinel-agent-ctl doctor --json
```

自检覆盖 8 个关键节点：`agent_bus` Socket 连通性、`desktop_context` 合成器窗口/工作区钩子、`spinel-os-mcp` stdio 握手与工具声明（当前注册 22 项）、`agent_tracker` 目录与 `/proc` 探针、`task_inbox` 读写、`perms_audit` 配置与日志、`os_primitives`（`grim` / `bwrap` / `spinel-sandbox` / `snapper`）及本地服务（`ollama` / `spinel-vllm` / `docker`）。

同时也可在桌面打开 **「Spinel Doctor」** 查看「**AI OS 总线与 MCP 网关**」体检条目。

---

## 四、`spinel-agent-ctl` 常用命令速查

```bash
# 1. 连通性与当前工作现场
spinel-agent-ctl ping
spinel-agent-ctl context

# 2. 会话状态上报与查看
spinel-agent-ctl report --agent Codex --status running --id s1 --title "重构建模" --summary "修改接口中"
spinel-agent-ctl report --agent Codex --status done --id s1 --summary "编译单测通过"
spinel-agent-ctl list
spinel-agent-ctl clear            # 清理已结束的 Done/Error 会话

# 3. Task Inbox 待办流转与零侵入命令行包装
spinel-agent-ctl todo add "补齐重试单测" --repo "$PWD" --agent Codex --priority high
spinel-agent-ctl todo list
spinel-agent-ctl wrap --agent Codex --task <task_id> -- <任意命令>
spinel-agent-ctl todo accept <task_id>

# 4. 权限设置与交互审批
spinel-agent-ctl perms
spinel-agent-ctl perms set tier1_clipboard=true tier1_screenshot=true tier3_policy=ask
spinel-agent-ctl approvals
spinel-agent-ctl approve <approval_id> allow   # allow | sandbox | deny

# 5. 生成 MCP 配置片段
spinel-agent-ctl mcp-snippet codex
spinel-agent-ctl mcp-snippet claude
```

---

## 五、`spinel-os-mcp` 开放工具列表（22 项）

- **会话与待办（Tier 0）**：`agent_report`、`agent_list`、`todo_list`、`todo_create`、`todo_claim`、`todo_complete`
- **桌面情境与代理（Tier 0 / Tier 1）**：`desktop_get_context`、`proxy_status`、`clipboard_recent`、`screenshot_capture`（支持 PNG Base64 多模态回传）、`doctor_diagnose`、`logs_tail`
- **瞬态交互界面（Tier 0 · Ephemeral UI）**：`ui_present_surface`（声明式渲染 `summary`、`kv_metrics`、`diff`、`table_preview`、`image_compare`、`controls`、`note` 并返回用户勾选结果）
- **安全沙箱与还原点（Tier 0 / Tier 2）**：`sandbox_status`、`sandbox_launch`、`sandbox_diff_surface`、`snapshot_checkpoint`
- **宿主机与交互审批（Tier 3）**：`workspace_focus`、`service_control`（`ollama` / `vllm` / `docker` / `cups`，其中 `status` 为 Tier 0）、`request_user_approval`
- **桌面组件**：`desktop_pin_widget`、`desktop_remove_widget`；具体调用限制以实现与审计记录为准，不把工具注册等同于任务级隔离。
