# Codex、Antigravity 与 GUI 接入核实

核实日期：2026-12-01。状态：文档与本地只读探测，未登录账户、启动模型任务、发送消息或操作应用。用户已确认使用个人 Google／AI Pro／Ultra 套餐。本文区分“有技术接口”“有适用接入条件”“本机实际验收”，不把三者混为支持承诺。

总设计见 [技术设计](AGENT_TECHNICAL_DESIGN.md)，统一语义见 [执行协议](AGENT_EXECUTION_PROTOCOL.md)。用户已明确允许 GUI 操作，后台协议不是唯一接入途径。

## 1. 接入结论

| 产品／通道 | 核对结果 | 当前设计状态 |
| --- | --- | --- |
| Codex App Server | 官方有 stdio 会话接口；本地 CLI 有对应命令 | 正式接口候选已核实，完整握手／真实任务未验收 |
| Codex GUI | 可设计独立工作流适配，不依赖后台接口 | 目标版本、窗口定位、可观察状态、沙箱运行及交付提取待实测 |
| Antigravity ACP | 官方介绍 agy acp 的编辑器集成，使用 stdio JSON-RPC | 技术协议存在；本项目调度用途的适用条件未确认，本机命令未检出 |
| Antigravity headless | 官方有脚本／CI入口；消费者套餐的第三方封装受到明确限制 | 当前个人套餐不将 agy -p 作为调度软件接入方案 |
| Antigravity GUI | 用户提出的正常应用界面操作路线 | 第一版目标候选；公开资料未核实消费者账户在本调度产品中的自动化使用边界，不宣称已获正式支持 |
| 飞书等 GUI | 通用桌面驱动可作为后续操作基础 | 按应用独立适配，首版不自动发送消息，不引入核心特判 |

GUI 操作不复用／导出应用 token，不调用私有接口；它也不自动解除产品的使用条件。沙箱解决执行与桌面干扰，不能替代账户接入核实。用户要求的 Codex＋Antigravity 双执行器目标保留，Google 未决时不得用 Gemini API、替身或仅启动窗口冒名验收。

## 2. Codex 正式接口候选

依据 [官方 App Server 文档](https://learn.chatgpt.com/docs/app-server)，首版候选为官方进程的 stdio 通道，版本匹配的 schema 限制在适配器内。领域层不保存品牌原始对象。

| 需求 | 协议映射与注意事项 |
| --- | --- |
| 握手／版本 | initialize、initialized；对实际 CLI 版本生成的 schema 做契约测试，不把最新网页当所有版本保证 |
| 派单／接续 | thread/start、turn/start、thread/resume；记录真实 thread／turn 标识 |
| 补充 | 活跃 turn 使用 turn/steer 并校验 expectedTurnId；无活跃 turn 按显式排队模式开始后续 turn |
| 跟进 | 通知流映射成有来源的任务事件；不能把日志文字或进程存活当成功 |
| 取消／交付 | turn/interrupt 与结束通知分别处理；执行完成后核对产物再验收 |
| 交互请求 | 识别版本支持的授权、用户问题／表单请求，映射到有期限和身份的问题对象；未知请求明确拒绝／中断，不能挂起或自动放行 |

本地探测使用 codex --version 与 app-server --help，得到 0.171.0-alpha.13.2；没有建立协议连接。尚需确认实际登录、可用模型、沙箱策略和问答请求形状。默认不附加到用户当前聊天，不采用全权限绕过开关。

上述接口方案与 GUI 方案分别登记能力。GUI 不会因存在正式接口就被暗中换为后台控制；两种通道都要独立验收。

## 3. Antigravity 核实与未决

[官方 ACP 说明](https://antigravity.google/docs/cli/acp/) 给出 agy acp，由客户端通过 stdin／stdout 通信；这是可评估的技术入口。[官方 headless 说明](https://antigravity.google/docs/cli/headless/) 描述单次提示运行。

[官方 FAQ](https://antigravity.google/docs/faq/) 在“Can I use Antigravity CLI headless mode in third-party coding agents or automate account switching?” 一节明确限制消费者套餐把 agy 封装进第三方应用；相邻条目也说明第三方使用账户的限制。文档同时提供编辑器 ACP 集成说明，其适用范围不能自行推导为允许本项目的无人值守调度。企业或 Google Cloud 账户也不能未经核实就视作自动获准。

当前结论：消费者 headless 路线不纳入实现；ACP 和 GUI 自动化在本产品用途下的正式支持边界待官方说明／确认。不能用“改走 GUI”作为已解决结论，也不要求用户仅为试验立即更换套餐。

需完成的核实包：

1. 确定是 Antigravity App／IDE／CLI 哪个版本、平台和登录方式；本会话 PATH 及宿主基本 PATH 未找到 agy／antigravity，不能据此断言用户未安装 GUI。
2. 获取适用于当前消费者账户及本调度用途的官方自动化说明或确认，记录出处、日期和范围；UI 正常登录不等于第三方后台接入授权。
3. 若适用范围成立，在测试沙箱验证目标应用能启动、登录、派单、中途补充、停止和提取交付。ACP 恢复／取消／steer 必须按协商能力核实，不从其他产品推断。
4. 不能取得确认时保持 unavailable／needs_provider_confirmation，给用户明确原因。框架和 Codex 的设计可继续审查，但完整双 Agent 验收保持未通过。

## 4. GUI 统一接入

应用适配器负责流程和完成判据；DesktopDriver 只提供环境、截图／语义信息、输入和租约。Codex、Antigravity、飞书规则各自位于适配层，不添加到 OS 核心或通用调度状态机。

GUI 循环为“观察→判断→取得租约→动作→观察核验”。新建会话、补充、停止和读取结果均需确认目标窗口及任务；输入发送后的未知结果不盲目重试。程序正在计算时可释放输入租约，稍后重新核对窗口和会话。

可选控制技术需分别实测：应用可访问的语义信息、视觉截图与模型、平台提供的输入通道。登录、验证码和需要用户确认的应用流程保留人工接管；不读取私有凭据或绕过页面验证。飞书发送属于外部副作用，只有用户明确授权的任务可执行。

## 5. SpinelOS 沙箱与本地控制驱动

只读源码核对：sandbox_manager.cpp 的 sandbox_runtime_dir／sandbox_socket_name 使用固定实例位置；配置包含 allow_network、sync_clipboard、rw_dirs、ro_dirs。sandbox_hostd.cpp 包含 wlroots screencopy、virtual-pointer、virtual-keyboard，并以 Relay 会话选择宿主／沙箱目标。

因此已有隔离桌面和输入技术基础，但以下仍需设计批准后的实际验证：本地驱动脱离 Relay、只允许沙箱目标、身份与帧关联、输入租约撤销、中文文本／组合键、缩放坐标、可见接管、退出回收，以及主／沙箱剪贴板隔离。不直接让 Node 连接远程隧道来模拟本地授权，不默认打开远程控制主机权限。

当前单实例按一个沙箱串行 GUI 控制建模；不宣称每个 Agent 已有独立桌面。用户已有沙箱数据与设置不动，测试需明确空闲环境和资料范围。应用在沙箱中的凭据、访问目录及网络能力须单独核对，不能因“有沙箱”宣称完整强隔离。

其他 Linux 的候选接口可参考 [RemoteDesktop](https://flatpak.github.io/xdg-desktop-portal/docs/doc-org.freedesktop.portal.RemoteDesktop.html) 和 [ScreenCast](https://flatpak.github.io/xdg-desktop-portal/docs/doc-org.freedesktop.portal.ScreenCast.html) Portal；协议存在不代表当前合成器后端支持。首版只验收实际实现的平台驱动。

## 6. 记录规则

每个真实接入记录执行器／应用版本、通道、平台、账户类型、适用官方依据、能力表、测试任务、产物、失败及跳过项。替身测试不计真实接入，人工粘贴／人工读取不计自动化成功；GUI 行为可观察也不等于内部会话状态已知。文档核实不会消耗用户账户或证明已打通任务。
