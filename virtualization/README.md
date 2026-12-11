# VM 显卡交接与恢复：模拟验证原型

本目录验证单显卡 Windows 模式的交接顺序、持久状态与独立恢复控制。运行环境为 **Linux、Python 3.10+ 标准库**；测试服务模板需要 `systemd-analyze`，进程独立性用例使用 Linux pidfd。

当前只提供显式 `--backend simulated`。没有真实设备后端、PCI 地址配置、外部命令执行或动态插件入口，不访问显卡/KVM，不操作桌面、驱动、GRUB、宿主服务或 Windows。设备只是用户指定私有目录中的 JSON 文件。它不是 Windows 运行环境，也不证明 RTX 3060 的复位和驱动恢复已经可用。

## 模块与状态

- `session_sim/controller.py`：交接、等待、恢复与阶段记录；根据重新读取的设备状态判断能否继续。
- `session_sim/device.py`：文件模拟设备与固定故障场景；每次归还显卡前也检查客体确实停止。
- `session_sim/store.py`：独占控制锁、原子检查点、只读观察和有界审计日志。
- `spinel-vm-session-sim.py`：本地控制入口；同一身份可以经已有 SSH 登录运行，未新增网络监听或远程权限。

```mermaid
stateDiagram-v2
    [*] --> Preflight
    Preflight --> Rejected: 条件不足，保留原桌面
    Preflight --> StopDesktop
    StopDesktop --> DetachGPU
    DetachGPU --> StartGuest
    StartGuest --> GuestRunning
    GuestRunning --> GuestRunning: 客体内部重启
    GuestRunning --> Recover: 退出、停止请求、超时
    StopDesktop --> Recover: 失败或中断
    DetachGPU --> Recover: 失败或中断
    StartGuest --> Recover: 失败或中断
    Recover --> Blocked: 客体未停、归属未知或恢复未验证
    Recover --> Complete: 确认客体停止、GPU归宿主、桌面已恢复
    Blocked --> Recover: 人工重新检查并重试
```

约束：

1. 动作执行前落盘意图；动作后重新检查效果。进程消失时，恢复程序重新观察模拟设备，而不是从旧阶段直接继续解绑或启动客体。
2. 客体尚在运行、内部重启或状态不明时，不把 GPU 交回宿主。请求停止有截止时间，超时进入 `blocked`，不无限重试、不伪报桌面恢复。
3. GPU 已经归还但桌面未恢复时，重试只启动桌面；不重复交出显卡。已恢复的失败记为 `recovered`，仍保留失败原因，不当作 Windows 正常运行验收通过。
4. 锁在进程退出后由内核释放；并发控制器返回 3。`status` 和 `request-stop` 不等待长任务控制锁；停止请求绑定 run ID，旧请求不能取消新任务。
5. `--recover-incomplete` 遇到未完成或阻塞记录时只做恢复，不自动重新启动 Windows。无法读取检查点/设备状态时保留现场并报错，不能创建一个新模型来冒充恢复。

## 私有目录试用

下面命令无需管理员权限；只运行模拟程序，不结束桌面。状态目录必须属于当前用户且权限为 0700，状态文件权限为 0600。

```bash
sim_state=$(mktemp -d /tmp/spinel-vm-sim.XXXXXX)
python3 -B virtualization/spinel-vm-session-sim.py \
  --backend simulated --state-dir "$sim_state" run
```

需要从另一个终端观察/停止时，使用 `run --scenario hold`；另一个终端用相同目录执行：

```bash
python3 -B virtualization/spinel-vm-session-sim.py --backend simulated --state-dir "$sim_state" status
python3 -B virtualization/spinel-vm-session-sim.py --backend simulated --state-dir "$sim_state" request-stop
```

控制器意外退出后，用同一目录执行 `recover` 或 `run --recover-incomplete`。显式 `recover` 不启动客体。不要手工修改 `devices.json` 来解锁或掩盖失败；故障场景应使用新的临时目录。

退出码：0 为模拟流程完成或显式恢复已验证；1 为前置拒绝、或本次运行失败但已恢复；2 为阻塞、状态损坏或配置错误；3 为已有控制器运行。`status` 的退出码只代表读取成功，必须检查其中的阶段与设备状态。故障场景 `controller-crash-after-detach` 会以 70 退出**当前新建的模拟进程**，用于验证真实的进程丢失窗口。

`session.json` 是检查点，`devices.json` 是模拟设备观测，`events.jsonl` 是事件日志。日志按 64 KiB 轮转，保留当前文件和两份备份；这些不是用户真实应用、设备或登录态日志。

## 独立控制与服务模板

`systemd/spinel-vm-session-sim.service.in` 是**未安装、未启用**的系统级模拟服务模板。入口路径需指向管理员拥有的一整份本目录，包含同级 `session_sim/`；不能只复制入口脚本。模板使用独立系统服务及私有状态目录，不依赖桌面的父进程、终端或图形会话。

模板使用 root 身份以便未来经已授权的 SSH 管理命令读取同一私有状态，但清空 capabilities、隐藏真实设备、禁止网络，文件系统只允许状态目录写入，并限制 CPU、内存和进程数。它不能当作真实显卡后端服务直接使用。[systemd 服务生命周期](https://www.freedesktop.org/software/systemd/man/latest/systemd.service.html)、[执行隔离](https://www.freedesktop.org/software/systemd/man/latest/systemd.exec.html)

模板没有开机启用入口。处理过的运行失败与阻塞不会自动重启；控制器非正常退出后可由服务管理器限次重启，并通过 `--recover-incomplete` 先恢复原会话。不会因重启控制器反复启动 Windows。SIGTERM/SIGINT/SIGHUP 转为停止请求，先尝试有界恢复。

本轮已用真实进程验证：启动器退出后，独立会话中的模拟控制器继续运行，另一个进程仍可查询/停止；SIGKILL 控制器后，第二个进程从检查点和设备观测完成恢复。**尚未在宿主结束图形会话、安装系统服务或从另一台设备实测 SSH。** `start_new_session` 的测试不能代替 logind/systemd 的真实会话生命周期验收。

## 测试与分发边界

```bash
PYTHONDONTWRITEBYTECODE=1 python3 -m unittest discover -s virtualization/tests -v
```

CI 的 quick-checks 独立运行上述测试。本轮本地验证在无网络、未传入硬件设备的 `spinelos-builder` 容器内进行，限制 0.5 CPU、128 MiB 内存和 64 个进程，源码只读挂载。没有修改 C++、CMake、桌面 UI 或部署脚本，因此未重复运行桌面重编译与整套图形回归来占用 AI 任务资源。

覆盖正常切换、前置拒绝、释放后出现占用、启动失败、动作超时但已生效、客体异常退出/内部重启/状态未知、关停超时、GPU/桌面恢复失败与人工重试、各动作前后进程中断、真实进程死亡/独立控制、损坏状态、权限/符号链接、并发排斥、日志轮转及失败、服务模板静态验证。

2026-12-12 最终代码完成后，限额容器中的 **37 项测试全部通过，无跳过**，其中动作边界用例含 12 个中断子场景。审查补齐了控制器恢复原因记录、恢复动作错误日志，以及日志轮转重新打开失败时保留原错误的处理；没有改动生产 C++ 组件。

本轮代码只进入开发仓库与 CI，不安装到系统，不新增实际软件包、运行时二进制、桌面入口或自启服务。ISO、装机、热部署、OTA 与本机升级六条路径均保持现有清单；不发布 OTA。

下一阶段仍须在用户安排的维护窗口内验证 IOMMU 分组、独立 SSH 控制、真实 PCI 全组归属与 GPU 客户端退出、显卡交出/交回和 greetd 恢复，然后再接 Windows。真实后端还需独立审查全局设备锁、权限、操作超时和观测可信度，不能直接把模拟动作换成 sysfs 写入便视为完成。
