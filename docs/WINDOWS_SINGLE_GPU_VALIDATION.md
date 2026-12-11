# 单显卡 Windows 切换：首轮技术验证

日期：2026-12-11。目标是在单显卡机器上结束 SpinelOS 图形会话，将显卡交给 Windows 虚拟机，Windows 退出后恢复 SpinelOS 登录界面。第一版不要求恢复原应用的内存状态。

## 首轮：不打断桌面的验证

首轮只读取宿主配置，并创建一个临时、不使用显卡和磁盘的 KVM 客体，没有修改引导配置。随后已按用户指示完成下述 IOMMU 启动准备；仍未停止桌面、解绑 PCI 设备、触发显卡复位或安装 Windows。

| 项目 | 实测结果 | 判断 |
| --- | --- | --- |
| CPU / 主板 | i5-12600KF / MAXSUN MS-Challenger B760M D4，BIOS B1.1G | 单独检查 CPU 虚拟化与 DMA 隔离，不能互相替代 |
| 显卡 | 唯一 GPU 为 RTX 3060，图形与 HDMI 音频 PCI function 分开 | 需要整体评估其 IOMMU 分组及音频 function |
| 内核 | 7.3.6-arch1-2，包含 KVM、Intel IOMMU、VFIO PCI 与 IOMMUFD 支持 | 内核功能已具备 |
| KVM | 当前用户可打开 `/dev/kvm`；API 12；成功创建 VM、vCPU、12 KiB 客体内存 | 不只是检查 CPU flags 或设备节点存在 |
| 指令执行 | 客体执行 `MOV AX,0x1234; HLT`，取得 `KVM_EXIT_HLT`，读取 RAX 为 `0x1234` | 硬件加速执行冒烟检查通过 |
| DMAR | 固件提供 ACPI DMAR 表；启动日志有中断重映射初始化 | 不等同于 DMA 重映射已启用 |
| IOMMU | 当前分组数量为 0；GPU 无 `iommu_group` 链接 | 当前不满足正常 VFIO 直通条件 |
| 默认配置 | `CONFIG_INTEL_IOMMU_DEFAULT_ON` 未启用，当前启动参数没有 `intel_iommu=on` | 优先进行一次性启用验证，尚未重启实测 |
| GPU 复位 | 图形 function 暴露 `reset`，`reset_method` 为 `flr bus`；音频 function 无独立 reset 文件 | 仅证明内核提供接口；不代表实际复位、驱动交回通过 |
| 图形会话 | greetd 正在运行，默认 greeter 为 `spinel-greeter-session`，系统有 GRUB 配置 | 恢复目标先定为登录界面，继续正常认证登录 |
| 资源快照 | 总内存约 23.3 GiB，根文件系统可用约 220 GiB | 可规划小规模试验，实际启动时重新检查可用资源 |
| 虚拟化软件 | 所查 QEMU、libvirt、OVMF、swtpm、virt-manager 软件包尚未安装 | 尚无可用的 Windows 虚拟机环境 |

KVM 小探针在 `spinelos-builder` 中以 `cc -std=c11 -Wall -Wextra -O2` 编译，在宿主以普通用户运行。探针使用 5 秒进程超时，退出时关闭客体与设备句柄；源码和二进制保存在忽略的 `build/windows-passthrough-probe/`，不作为产品分发。

## 当前结论

**CPU 虚拟化验证通过；显卡直通与自动返回尚未验证。** 目前的第一个阻碍是 IOMMU 未启用，不能把 VFIO 模块存在、显卡复位文件存在或 KVM 测试成功写成“单显卡切换已可用”。

现已通过下述独立 GRUB drop-in 准备 `intel_iommu=on`，下一次默认启动生效，无需再手动编辑启动项。进入桌面后重新检查分组与启动日志；如果仍没有分组，再检查固件中的 VT-d 配置与 DMAR 初始化错误。[内核参数说明](https://docs.kernel.org/admin-guide/kernel-parameters.html)

需要确认 GPU 及 HDMI 音频所在组包含哪些设备，是否可以在不影响系统盘、网络或其他必要设备的情况下分配。分组尚不可见，本轮不能给出隔离可用结论。[VFIO 所有权与分组](https://docs.kernel.org/driver-api/vfio.html)

## 已完成：本机启用准备与回退

2026-12-11 完成宿主管理员认证后写入，仅针对本机实验，不修改 ISO、安装器或其他机器的默认启动策略：

- `/etc/default/grub.d/99-spinel-iommu.cfg` 为正常启动追加 `intel_iommu=on`，将菜单改为显示 8 秒；原 `/etc/default/grub` 保持原样。
- `/etc/grub.d/42_spinel_iommu_rollback` 提供顶层 **SpinelOS - IOMMU OFF (rollback)** 启动项。沿用本机原先可启动的内核、root 参数及 initrd 路径，显式使用 `intel_iommu=off`。
- 原 GRUB 配置、defaults、环境块与实验校验信息备份到 `/var/lib/spinelos/iommu-backups/20261211T213552+0800/`，目录权限 0700。`/var/lib/spinelos/iommu-backups/latest` 指向该备份。
- 新 GRUB 配置先在临时文件生成，通过 `grub-script-check` 及参数检查后原子替换。已核对默认启动恰好一个 `on` 参数、回退项恰好一个 `off` 参数、8 秒可见菜单、原配置摘要、root 所有权及备份完整性。
- 回退脚本已在临时目录测试成功移除/重建、重建失败后恢复实验配置、检测到后续修改时拒绝覆盖；没有在本机执行撤销来冒充启动验收。

**启用生效仍需重启，用户已于 2026-12-12 暂缓重启，以保持正在运行的 AI 任务。** 等用户安排维护窗口，再保存工作并在宿主终端执行 `sudo reboot`，启动时选择默认 **SpinelOS Linux**。配置准备不等于运行内核已经开启 IOMMU；配置完成时仍是原 boot ID、原 NVIDIA 驱动及 0 个 IOMMU 分组，greetd、sshd、NetworkManager 正常运行。

若启用后无法进入桌面，在 8 秒菜单中选择 **SpinelOS - IOMMU OFF (rollback)**。进入系统后可执行：

```bash
sudo /var/lib/spinelos/iommu-backups/latest/rollback.py
sudo reboot
```

撤销脚本只移除未被修改过的本次实验文件，按现有其他配置重建并检查 GRUB；失败时恢复实验文件。不会盲目覆盖后续系统更新生成的引导配置，也不会修改正在运行内核的状态。

重启后继续本节以下的分组与交接验证。GPU 尚未绑定 VFIO，没有安排自动关桌面、自动启动 Windows 或自动解绑显卡；真正的显卡交接需要先准备独立恢复控制链路。

## 不重启期间的模拟验证

2026-12-12 按用户指示推进交接状态机与独立恢复控制，代码及运行方式见 [virtualization/README.md](../virtualization/README.md)。本轮只接文件模拟设备，覆盖正常/失败流程、客体内部重启、截止时间、并发控制、控制器进程死亡后的恢复与启动器退出后的独立观察/停止；系统服务只提供未安装的模拟模板。

所有本地测试均在限额、无网络、未传入硬件设备的容器中执行，不调用显卡或桌面命令，不运行 KVM 客体，不安装宿主服务。模拟验收不能替代真实的 IOMMU 分组、显卡复位、Windows 驱动和自动返回桌面实测。

## 后续验证顺序与验收

1. **重启启用 IOMMU。** 分组出现，列明 GPU/音频同组成员，系统盘、网络和当前桌面正常。仅开启 IOMMU，不在此阶段提前绑定启动显卡到 VFIO。
2. **准备独立恢复控制。** 虚拟机与交接控制器在系统级服务中运行，不能依赖即将退出的桌面进程。实际测试从独立 SSH 客户端确认控制链路可用；sshd 处于 active 不是远程恢复已验收的证据。
3. **先验证 GPU 交出与交回。** 保存工作，退出图形会话，确认所有 GPU 客户端退出，包括后台计算任务。仍被占用时中止，不无差别杀进程。验证驱动解绑、VFIO 绑定、释放与驱动重新初始化，并恢复 greetd 登录界面。这一步不必先安装 Windows，但仍会中断本机显示。
4. **安装并测试 Windows。** 先通过普通虚拟显示完成安装，再验证 GPU 直通、Windows 原厂驱动与真实负载。Windows 需能关机，虚拟机需完全退出，然后才恢复宿主图形会话；不能在 Windows 安装过程的重启之间抢回显卡。
5. **验证生命周期恢复。** 连续进行至少 5 次启动/正常关机返回，并测试启动失败、客体退出异常与恢复失败。正常返回不重启宿主；显卡无法复位或重新初始化时明确标记失败，不无限重试、不声称已恢复。

libvirt 的设备管理和退出后的 `release` 事件可用于组织恢复，但恢复 greetd 的动作需要集成。hook 不应同步回调 libvirt 自身；复杂恢复交给独立控制器，避免钩子死锁。[libvirt hooks](https://libvirt.org/hooks.html)

## Windows 如何安装

2026-12-12 本机已按用户要求完成 QEMU/libvirt、OVMF、swtpm、VirtIO 与离线安装配置准备，详见 [安装环境记录](../virtualization/README.md#windows-安装环境离线准备)。状态为 **安装材料已准备，Windows 尚未安装，虚拟机尚未注册/启动**。相关服务仍关闭，未重启或解绑显卡。

- 最终需要一套真实 Windows；不需要把 Windows 安装到现有系统分区。第一轮采用独立 qcow2 虚拟磁盘，避免占用或改写现有系统盘分区。
- 初始试验可规划 6 vCPU、8 GiB 内存、96 GiB 虚拟磁盘容量；qcow2 按实际写入增长，仍需预留安装、更新与快照空间。这是试验配置，不是性能承诺。
- 使用微软官方 x64 安装 ISO，配置 UEFI、Secure Boot 能力和 TPM 2.0；正常使用需具备相应授权。虚拟 TPM 使用独立状态，不直通宿主正在使用的 TPM。[官方 ISO](https://www.microsoft.com/zh-cn/software-download/windows11)、[Windows 11 要求](https://www.microsoft.com/en-us/windows/windows-11-specifications)
- 首轮未创建 Windows 磁盘；后续离线准备已采用用户提供的 Windows ISO，下载上游 VirtIO ISO，并生成 96 GiB 稀疏磁盘及独立 UEFI 文件。未进行无人值守安装或启动客体。真实直通仍需先验证 IOMMU；普通虚拟显示安装 Windows 本身不以 IOMMU 为前置条件。

## 暂不做内存状态恢复

直接冻结图形进程不会释放它们持有的 GPU 资源，不能据此承诺驱动解绑后还能继续使用原上下文。整机休眠则会停止负责运行 Windows 虚拟机的宿主，不能作为两套系统同时驻留的切换办法。

第一版只保留宿主内核与不依赖被结束图形会话的后台服务，重建登录界面与新桌面。应用会话重开或文档恢复可后续单独评估，当前不引入通用图形进程检查点恢复工程。
