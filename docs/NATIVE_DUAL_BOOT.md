# Windows 11 安装与双系统管理

在已安装的 SpinelOS 里打开 **系统设置 → 双系统管理**。窗口独立运行，关闭设置页不会中断部署。默认只读检查启动顺序和磁盘。若固件变量仅管理员可读，点击“授权检查”。不修改变量权限，不覆盖已有的一次性启动安排。

## 在独立空盘上安装（实验性）

请先备份重要数据，核对设备是否符合 Windows 11 要求，并使用合法、可信的 Windows 11 x64 安装介质。向导不验证 ISO 的发布者或许可证。安装后仍要在 Windows 中完成首次设置与激活。

1. 需要已用 UEFI 启动的 SpinelOS，默认启动项为 SpinelOS，没有已登记的 Windows 或待执行的 BootNext。目标为独立内置 SATA 或 NVMe 空盘，容量 64 GiB 至 4 TiB，逻辑扇区 512 字节，须有可读型号和序列号。已分区、已挂载、有文件系统签名、正在使用的盘均不支持。不会自动缩分区、删除分区、改 fstab 或清空已有 Windows。无签名不能证明盘上没有重要数据。
2. 点击“准备工具”按需安装 QEMU、OVMF、xorriso 等。准备阶段需要可访问的 KVM、可供分配的 5 GiB 内存和至少 48 GiB 的用户缓存空间。安装时如软件源过旧，请先正常更新系统。系统镜像不预装完整虚拟机套件。
3. 选择含单个 install.wim 或 install.esd 的 UDF ISO，核对版本和目标盘，点击“准备系统”。普通用户身份的 Windows PE 在无网络环境下只看到安装介质、应答光盘和临时稀疏磁盘。它自动创建 EFI、MSR、Windows 和恢复分区，执行 DISM、BCDBoot 和 ReAgentC。准备阶段可以取消。此时不会写物理硬盘。
4. 再次核对型号、容量和序列号。**输入完整序列号，点击“清空硬盘并安装”并授权后会覆盖整盘。写入不可撤销，不能断电、休眠或拔盘。** 写入前再次检查设备编号、磁盘序列、分区、占用和首尾签名。写入后回读数据，核对 GPT 和 EFI 文件，再追加固件启动记录。保留 SpinelOS 首项，不自动重启。系统正常使用时 Windows 原生运行。
5. 若写入过程中失败，不要从目标盘启动。若显示磁盘已写入但未确认启动项，先重新检查。仅当独立盘上已有唯一可识别的 Windows ESP、bootmgfw.efi 和 BCD，且未登记时，才可用“修复启动项”补登记。此操作不重建 BCD，不修复损坏的文件系统。原启动顺序与盘信息记录在 /var/lib/spinelos/native-windows/，记录不含原盘数据，不能用来恢复文件。

## 已有双系统

- 管理窗口显示当前、默认和一次性启动项。磁盘信息按引导分区所在盘显示，独立系统卷未加密且未挂载时，可授权尝试读取同盘 Windows 维护版本号。共用 ESP 或多系统盘不能保证该版本号对应目标系统。
- 只有选择“设 Windows 为默认”或“设 SpinelOS 为默认”并通过认证才会将该项移到首位。设 Windows 为默认后，需用主板启动菜单回到 SpinelOS 再改回。该操作与一次性切换分开。
- 参考微软的 [Windows 映像部署流程](https://learn.microsoft.com/en-us/windows-hardware/manufacture/desktop/capture-and-apply-windows-using-a-single-wim?view=windows-11)。

## 使用

1. 先分别确认 SpinelOS 与 Windows 可通过主板 UEFI 菜单独立启动。可以让两块盘各自拥有 EFI 系统分区，也支持共用同一个 EFI 系统分区。保留 SpinelOS 为默认启动项。安装 Windows 前备份目标盘数据和现有引导资料，核对盘的型号与容量。
2. 登录 SpinelOS，打开顶栏左上角系统菜单，选择「切换到 Windows...」。保存工作后点「重启到 Windows」，再完成管理员认证。取消或关闭对话框不会设置启动项。普通「重新启动」和「关机」保持原行为。
3. 在 Windows 中使用「重新启动」回到默认系统。也可以把 [Return-to-SpinelOS.cmd](../scripts/windows/Return-to-SpinelOS.cmd) 复制到 Windows 桌面，双击并按 Y 确认。它调用系统的正常重启，不强制关闭应用，不改 BCD。关机会让机器保持关机，下次按电源键才启动。Windows 安装和多轮更新期间请按安装程序要求继续进入 Windows，完成后再设置 SpinelOS 优先。

UEFI 只在下一次启动尝试指定目标。能否返回 SpinelOS 取决于固件与 GRUB 的默认项、Windows 更新的临时启动安排和各系统的可启动性。若 Windows 安装或更新改变了默认顺序，请用主板启动菜单选择 SpinelOS，并在固件中恢复默认顺序。两个系统的内存会话不会跨重启保留。

## 没有切换入口时

在已安装的 SpinelOS 宿主终端执行只读检查。

```bash
spinel-dual-boot --check
spinel-dual-boot --check-reboot
efibootmgr -v
lsblk -o NAME,SIZE,PARTTYPE,PARTUUID,MOUNTPOINTS
```

- `--check-reboot` 额外调用 systemctl 的模拟重启，不写 BootNext、不实际重启。若读取固件需要认证，可执行 `pkexec /usr/local/bin/spinel-dual-boot --check-reboot`。实际切换时，辅助程序负责以管理员权限操作固件，只有 systemctl 子进程以发起请求的用户身份运行，保留对其他登录用户和关机阻止条件的检查。
- Shell 在构建系统菜单时异步探测一次。更换启动盘或修改固件配置后重新登录。Live、沙箱、传统 BIOS 和只有 SpinelOS 的系统不显示直接切换入口。固件变量受限时顶栏改为打开管理窗口。
- 需要 Python 3、efivarfs、efibootmgr、lsblk、pkexec 和支持检查关机阻止条件的 systemd。沿用 SpinelOS 现有组件，无新增常驻服务或虚拟化依赖。
- 当前 UEFI 启动项必须排在 BootOrder 首位，指向挂载在 /boot/efi 的 GPT EFI 系统分区，路径为 EFI/SpinelOS/grubx64.efi 或 EFI/BOOT/BOOTX64.EFI。要求 BootOrder 中恰好一个有效候选指向 EFI/Microsoft/Boot/bootmgfw.efi，所在分区可识别且 PARTUUID 唯一。只检查固件设备路径、启用状态和分区信息，不挂载其他盘或认证其文件内容。即使存在引导记录，文件损坏或缺失仍可能让固件回退。
- 已存在 BootNext 时不覆盖它。有多个候选时请从固件菜单手动选择。不会根据 NTFS 卷标、应用图标、磁盘编号或 ISO 文件推断 Windows 所在位置。

## 故障处理与验收

提权工具只接受固定操作。在锁内重新核对候选项，写入 BootNext 后读回校验，再请求走固件的完整重启。若命令报错，只尝试清除与本次目标一致的 BootNext。清理失败、其他程序同时操作、突然断电或进程被强杀时，下一次启动仍可能受影响。重启前先用 efibootmgr 核对；仅当确认该项是本次遗留且不再需要时，执行 `sudo efibootmgr -N` 删除一次性安排，随后再核对。一次性切换不改 BootOrder、GRUB、Windows BCD、IOMMU 或驱动。

自动化验证覆盖模拟 UEFI 变量、命令失败回退、菜单 IPC 路由、沙箱限制和安装清单。实机验收需要一台已装两套系统的机器。核对取消后无 BootNext，确认后 Windows 原生启动，正常重启回到 SpinelOS，再核对 BootOrder 未变化且 BootNext 已消耗。另测一次 Windows 关机后手动开机。仅有 SpinelOS 的主机只能验收隐藏入口和只读诊断。

参考 [UEFI Boot Manager](https://uefi.org/specs/UEFI/2.10/03_Boot_Manager.html)、[efibootmgr](https://manpages.debian.org/unstable/efibootmgr/efibootmgr.8.en.html)、[Windows shutdown](https://learn.microsoft.com/windows-server/administration/windows-commands/shutdown/)。
