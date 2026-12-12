# 原生 Windows 双系统切换

## 使用

1. 先分别确认 SpinelOS 与 Windows 可通过主板 UEFI 菜单独立启动。可以让两块盘各自拥有 EFI 系统分区，也支持共用同一个 EFI 系统分区。保留 SpinelOS 为默认启动项。安装 Windows 前备份目标盘数据和现有引导资料，核对盘的型号与容量。本功能不承担安装、分区或修复引导的工作。
2. 登录 SpinelOS，打开顶栏左上角系统菜单，选择「切换到 Windows...」。保存工作后点「重启到 Windows」，再完成管理员认证。取消或关闭对话框不会设置启动项。普通「重新启动」和「关机」保持原行为。
3. 在 Windows 中使用「重新启动」回到默认系统。也可以把 [Return-to-SpinelOS.cmd](../scripts/windows/Return-to-SpinelOS.cmd) 复制到 Windows 桌面，双击并按 Y 确认。它调用系统的正常重启，不强制关闭应用，不改 BCD。关机会让机器保持关机，下次按电源键才启动。Windows 安装和多轮更新期间请按安装程序要求继续进入 Windows，完成后再设置 SpinelOS 优先。

UEFI 只在下一次启动尝试指定目标。能否返回 SpinelOS 取决于固件与 GRUB 的默认项、Windows 更新的临时启动安排和各系统的可启动性。若 Windows 安装或更新改变了默认顺序，请用主板启动菜单选择 SpinelOS，并在固件中恢复默认顺序。两个系统的内存会话不会跨重启保留。

## 没有切换入口时

在已安装的 SpinelOS 宿主终端执行只读检查。

```bash
spinel-dual-boot --check
efibootmgr -v
lsblk -o NAME,SIZE,PARTTYPE,PARTUUID,MOUNTPOINTS
```

- Shell 在构建系统菜单时异步探测一次。更换启动盘或修改固件配置后重新登录。Live、沙箱、传统 BIOS 和只有 SpinelOS 的系统不显示入口。
- 需要 Python 3、efivarfs、efibootmgr、lsblk、pkexec 和支持检查关机阻止条件的 systemd。沿用 SpinelOS 现有组件，无新增常驻服务或虚拟化依赖。
- 当前 UEFI 启动项必须排在 BootOrder 首位，指向挂载在 /boot/efi 的 GPT EFI 系统分区，路径为 EFI/SpinelOS/grubx64.efi 或 EFI/BOOT/BOOTX64.EFI。要求 BootOrder 中恰好一个有效候选指向 EFI/Microsoft/Boot/bootmgfw.efi，所在分区可识别且 PARTUUID 唯一。只检查固件设备路径、启用状态和分区信息，不挂载其他盘或认证其文件内容。即使存在引导记录，文件损坏或缺失仍可能让固件回退。
- 已存在 BootNext 时不覆盖它。有多个候选时请从固件菜单手动选择。不会根据 NTFS 卷标、应用图标、磁盘编号或 ISO 文件推断 Windows 所在位置。

## 故障处理与验收

提权工具只接受固定操作。在锁内重新核对候选项，写入 BootNext 后读回校验，再请求走固件的完整重启。若命令报错，只尝试清除与本次目标一致的 BootNext。清理失败、其他程序同时操作、突然断电或进程被强杀时，下一次启动仍可能受影响。重启前先用 efibootmgr 核对；仅当确认该项是本次遗留且不再需要时，执行 `sudo efibootmgr -N` 删除一次性安排，随后再核对。工具不改 BootOrder、GRUB、Windows BCD、IOMMU 或驱动。

自动化验证覆盖模拟 UEFI 变量、命令失败回退、菜单 IPC 路由、沙箱限制和安装清单。实机验收需要一台已装两套系统的机器。核对取消后无 BootNext，确认后 Windows 原生启动，正常重启回到 SpinelOS，再核对 BootOrder 未变化且 BootNext 已消耗。另测一次 Windows 关机后手动开机。仅有 SpinelOS 的主机只能验收隐藏入口和只读诊断。

参考 [UEFI Boot Manager](https://uefi.org/specs/UEFI/2.10/03_Boot_Manager.html)、[efibootmgr](https://manpages.debian.org/unstable/efibootmgr/efibootmgr.8.en.html)、[Windows shutdown](https://learn.microsoft.com/windows-server/administration/windows-commands/shutdown/)。
