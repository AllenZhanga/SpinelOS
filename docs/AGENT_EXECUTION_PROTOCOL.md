# 调度执行协议与任务状态机 v1（设计稿）

日期：2026-12-01。状态：待确认，尚无运行时实现。与 [技术设计](AGENT_TECHNICAL_DESIGN.md) 配套；本文是任务执行语义的唯一设计依据，品牌接入映射见 [接入核实](AGENT_INTEGRATIONS.md)。现有 OS Task Inbox 的状态不会被本协议自动覆盖。

## 1. 数据对象及标识

| 对象 | 必要字段与含义 |
| --- | --- |
| Task | task_id、目标、验收项、资料／目录范围、指定或允许的执行器／通道、配置版本、预算、state、revision |
| Step | step_id、task_id、职责、依赖、输入产物引用和写入资源；创建／修改依赖时检查环 |
| Attempt | attempt_id、step_id、执行器及版本、channel、环境、当前阶段、后端句柄、起止原因；一次重试创建新尝试 |
| Message | message_id、task_id、attempt_id、目标会话／turn、内容引用、投递模式、投递证据和状态 |
| Question | question_id、所属尝试、后端请求／窗口引用、选项或字段、有效 revision、是否已解决 |
| Artifact | artifact_id、所属尝试、授权范围内位置、类型、修订／摘要、来源、验证记录；不是任意文件路径 |
| Event | event_id、任务内递增 sequence、task_id、step_id／attempt_id、类型、时间、关联请求、数据及证据 |
| Effect | effect_id、request_id、动作摘要、当前尝试标记、pending／inflight／confirmed／unknown、外部结果引用 |

相同 task_id 不代表相同 attempt_id。进程 PID、窗口标题和品牌名称不能单独作为会话身份；标识绑定配置版本、环境 epoch 与实际句柄。运行时负责生成领域标识和序号，适配器不能自行宣称新任务权限。

## 2. 版本、请求与错误

统一请求字段为 protocol_version、request_id、task_id（创建时无）、expected_revision（有修改时）、operation、payload。接入层做大小和 schema 校验，运行时再校验授权、能力和状态。

- request_id 在调用者范围内唯一。同编号且规范化请求相同，返回原受理结果；同编号但内容不同返回 conflict。受理结果表示已持久记录，不表示实际执行完成。
- 更新按 expected_revision 乐观并发校验；过期返回 conflict 和当前版本，不替用户覆盖新状态。
- 外部事件在适配器连接内有顺序标识，运行时再分配持久序号。重复去重，跨尝试／旧 epoch 的事件只作审计，不能改变当前任务。
- 错误统一分类：invalid_request、unsupported、conflict、unauthorized、unavailable、timeout、transport_error、backend_failed、unknown_outcome、verification_failed、resource_exhausted。错误带阶段、可安全重试性和脱敏原因。
- 新增可选字段允许兼容；未知动作、状态或破坏性版本拒绝。收到未知品牌事件时保存有界诊断，不猜测成功。

## 3. 执行器契约

| 操作 | 输入／输出及保证 |
| --- | --- |
| probe | 版本、接入可用性、授权状态、运行环境及能力表；只探测，默认不启动任务或登录 |
| start | 目标、资料引用、验收项、cwd、权限／预算及 execution_key；返回本地执行句柄并异步确认真实会话；未知发送结果不重试启动 |
| send | 原尝试、消息编号、会话／turn、模式 steer／queue_after_turn／answer_question；返回受理和后续投递证据，不假定支持所有模式 |
| observe | 从事件位置观察进度、问题、产物和完成；GUI 路径包含经授权的界面观察，不能用进程存活替代 |
| inspect | 查询可确认的当前状态及证据；后端没有查询接口时明确返回不可观察，不能虚构百分比 |
| cancel | 对指定尝试提出停止；返回 request_accepted，真正停止需终止事件或核验证据 |
| resume | 仅对支持持久会话的后端调用；先核对原句柄与实际现场，再决定接续或人工处理 |
| collect | 提供产物、原始结果引用及尚未核实部分；成功退出仅是执行证据之一 |

能力表至少包含 channel、supports_live_input、supports_next_turn_input、supports_questions、supports_cancel、supports_inspect、supports_resume、supports_artifacts、supports_usage 及对应限制。支持度采用 verified／documented／unsupported／unknown，不把文档支持当成本机验收。

消息投递状态为 recorded→delivery_pending→delivered，或 delivery_unknown／rejected。delivered 的证据种类必须保留：protocol_ack、message_visible 或其他已定义证据；是否进入后端上下文／实际处理另有 consumed 证据，未知保持 unknown。GUI 中看到消息不能据此宣称 Agent 已理解或执行。

运行中 steer 不支持时，不擅自终止当前执行或另建会话；若调用者明确选择排队，则持久等待当前 turn 结束后再送下一 turn。投递前重新核对 turn／question／窗口及任务 revision，任务终结后未投递消息明确拒绝并说明原因。

## 4. 任务状态与转换

| 状态 | 含义 |
| --- | --- |
| queued | 输入有效，等待规划、依赖、资源或下一步骤 |
| dispatching | 已持久记录派单，等待执行器明确接受或核对发送结果 |
| running | 当前至少一个步骤正在执行／规划，状态有来源 |
| waiting_user | 当前推进所必需的问题或授权等待用户，关联 question_id；其他不依赖它的步骤可继续 |
| awaiting_review | 所有要求的执行／审查步骤结束，产物和验证清单已记录，等待最终验收 |
| cancel_requested | 停止请求已记录，当前执行及未知副作用尚未确认停止 |
| reconciling | 断连、身份变化或动作结果不明，正在核对；停止新的依赖性副作用 |
| interrupted | 当前无法可靠继续或核对，需要显式恢复决定 |
| succeeded | 必要验收项通过且验收方明确接受，记录对应产物修订 |
| failed | 有确证的失败或预算耗尽，且不存在未核对的运行／副作用 |
| cancelled | 已确认停止及未派发动作撤回；不表示已执行动作被撤销 |

Task 状态由运行时依据子步骤聚合，首版每个任务按依赖顺序推进步骤；不同任务最多并行两项。规划可生成依赖图，但不做同一任务多分支并行的复杂聚合。资源等待是 queued 的 reason，不另起品牌特有状态。

| 允许的转换 | 条件／动作 |
| --- | --- |
| queued → dispatching | 依赖完成、执行器可用且有授权／预算，事务写入动作；GUI 输入还需租约 |
| dispatching → running | 后端接受或 GUI 中核对目标会话与已发送消息，保存明确证据 |
| dispatching → failed | 明确未启动且失败不可恢复；结果可能已发出时改进 reconciling |
| running → queued | 一个步骤已完成，存在可推进的后续步骤；不重复前一步 |
| running／queued／dispatching → waiting_user | 记录需要用户的有效问题；若 dispatch 结果未知则先 reconciling |
| waiting_user → queued／running | 对有效问题提交答案，按原阶段恢复；重新校验权限和后端请求仍有效 |
| running → awaiting_review | 所有必需步骤已有结束结果，产物与验证清单齐备；未通过的检查明确列出 |
| awaiting_review → succeeded | 所有必需检查通过，验收引用当前产物修订，用户或事先明确授权的验收策略接受 |
| awaiting_review → queued | 明确拒收并创建修正步骤／尝试，保留旧产物和审查证据 |
| 非终态 → cancel_requested | 用户取消、预算停止或必要的控制动作；不直接宣称已停 |
| cancel_requested → cancelled | 已确认后端停止、没有未知在途副作用，撤回未派发消息和动作 |
| 活跃状态 → reconciling | 连接／服务中断、UI 身份丢失、输入发送不明或实际动作缺回执 |
| reconciling → running／waiting_user／awaiting_review | 核对原执行及产物后恢复，记录原因和引用，不重新发起已完成动作 |
| reconciling → cancelled／failed | 有对应确证，终态条件全部满足 |
| reconciling → interrupted | 无法取得可靠证据、恢复能力缺失或需要人工决定 |
| interrupted → reconciling | 显式恢复请求，先核对现场；不能直接重新启动 |
| running／queued／waiting_user → failed | 明确失败，当前无未知动作；仍可能在后台运行时先请求停止／核对 |

终态默认不可直接改写。后续工作新建关联任务；失败重试也须显式创建新尝试并经过安全检查，不能把 unknown_outcome 当作普通失败自动重跑。迟到的完成事件不能覆盖取消意图；取消中若工作已经结束，先核对副作用和最终结果，再记录实际终止原因。

## 5. GUI 与桌面租约子协议

通用 DesktopDriver 操作为 describe_environment、observe、acquire_input、act、release_input、takeover。act 只接受已验证的 click／scroll／key／text 等动作，含 environment_id、desktop_epoch、window_ref、frame_id、lease_id、attempt_id 和 action_id，不接受任意 shell 命令。

流程：取得输入租约→观察目标→验证身份／画面→持久记录动作意图→执行一个有界动作→观察后置状态→记录证据→释放租约。窗口改变、租约过期、显示变更或接管使旧 frame／lease 无效，返回 conflict／unavailable 并停止输入。

UI 观察是执行器事件的来源之一。区分：已输入文本、已点击发送、消息可见、生成中、等待提问、出现交付、交付核对完成；按钮消失或动画停止单独不足以证明成功。任务编号与界面可见会话绑定，失败时人工重新关联，不靠模糊标题选窗。

主桌面和沙箱桌面使用不同环境标识；首版驱动只允许获准的沙箱环境。用户接管撤销输入租约；调度任务进入 waiting_user 或 interrupted。停止应用任务不等于退出整个应用，取消不能关闭用户其他会话。

接管期间若停止应用也依赖 GUI，cancel 只能维持已请求状态并提示人工停止或重新授予控制，不能为取消而绕过租约。输入租约释放不代表应用后台工作已停，工作区写入锁直到执行结束或核对完成才释放。

## 6. 事件、持久队列与重启

事件类型包括 task.state_changed、attempt.accepted／progress／question／completed／failed、message.delivery_changed、artifact.recorded、verification.recorded、desktop.lease_revoked。原始品牌事件先通过适配器校验和关联，再提交到运行时；审计和 SSE 的顺序来自持久 sequence。

只有已提交事件才能对外发布。订阅以 last_sequence 补读，慢读者通过快照恢复；丢 UI 连接不停止执行。截图／长日志作为有界产物引用，不把二进制放入每条状态事件。模型决策只在任务、问题、失败、交付或用户补充时触发，重复心跳／日志合并。

重启后先将未决尝试标记 reconciling；pending 且明确未发送的动作可恢复，inflight 或 unknown 必须检查。外部后端未提供幂等保证时，本地 execution_key 只能去重本地请求，不能证明外部正好执行一次。GUI 点击发送后的断连尤其不能靠再点一次恢复。

数据库写失败时不继续提交外部动作；执行后写回失败时保留未知状态并停止相关步骤。服务重启不自动杀死或重启所有应用，不自动改变沙箱配置。

## 7. 验收和权限语义

每个任务创建时定义必要验收项；用户修改目标必须生成新的要求版本。验证记录绑定尝试、要求版本、文件摘要／修订、执行环境与证据。文件再次变化时旧验证失效；外部测试或用户查看时还须防止路径逃逸和符号链接指向未授权位置。

主模型提议不能变成授权；应用页面和第三方消息也不能成为新的用户命令。授权缺失则形成独立问题，正常已授权动作不反复询问。飞书等应用的发送、删除或发布只在用户明确任务授权范围内执行，否则保留草稿或请求授权。截图权限不等于输入权限，取消许可不等于删除许可。

task_inbox 的 review 是用户待办阶段，与新协议 awaiting_review 通过集成适配映射；当前不迁移其文件、不让两处同时写任务事实。
