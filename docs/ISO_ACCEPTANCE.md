# ISO 启动、安装、升级与输入法性能验收

## 最新完整镜像实测（2026-11-29）

已收到宿主构建的 `out/spinelos-2026.11.29-x86_64.iso`，内置系统版本 **0.1.222-b183727**、输入法 **0.4.2**。SHA-256：`a4b17e8a65f281131463b87447eb614db9e0b83d10e377784449536dec71eb16`。从镜像提取的 squashfs SHA-512 与 ISO 自检清单一致。以下测试直接使用只读原版 ISO，启动／安装前没有替换其程序，也没有使用上一轮的外壳包装器。

| 项目 | 新镜像结果 |
| --- | --- |
| UEFI、BIOS Live | 两者均进入桌面，输入法／监督进程运行，默认 65,125 词，XIM 关闭；外壳日志无崩溃 |
| UEFI + ext4、BIOS + ext4 原版安装 | 两者均完成 100%；GRUB 分别安装 EFI 与 i386-pc 引导，无安装补丁 |
| 断开光盘后的硬盘启动 | 两者根文件系统均为 `/dev/vda2`，各完成至少三次虚拟硬盘冷启动复核，账户／组正确；桌面、输入服务运行；NetworkManager active，networkd/iwd inactive，失败单元为 0 |
| 同版本组件更新重应用 | 从新镜像提取其真实 Runtime 组成只读测试包，调用 `spinel-ime-install --source`，配置及合法个人学习 WAL 校验和不变；再重启后 page_size=5、learning=1、服务 running，无 Fcitx 残留 |
| 权限抽查 | `/tmp` 为 1777、输入程序 755、默认词库 644；启动后日志目录实际具有运行时 ACL |
| 已知未关闭项 | UEFI 的虚拟 DVD Live 启动存在下述光驱 loop 探测失败；BIOS Live 及两种硬盘安装后的失败单元均为 0 |

同版本重应用证明当前更新事务的幂等性和数据保留，不冒充新版本发布／签名 OTA／内核或系统包升级。旧系统 0.3.0→0.4.2 的组件迁移结果保留在下一节。物理机、btrfs、分区／双系统安装、Secure Boot 尚未验收。

UEFI 光驱告警已定位：`99-systemd.rules` 对 `ID_CDROM=1`、`ID_PART_GPT_AUTO_ROOT_DISK_NEEDS_LOOP=1` 的光驱启动 `systemd-loop@.service`；该 ISO 的混合光盘上 `systemd-dissect` 返回 `No suitable partitions found`。此项未通过屏蔽单元或清空失败状态伪装解决；它没有阻止本轮 Live 桌面／安装，断开 DVD 后的硬盘启动没有该失败。原始证据为 `new-uefi-loop.log`、`new-loop-rules.log`。

日志中的 `Unrecognised xattr prefix system.posix_acl_*` 与上下文上传体积无关，表示压缩工具不识别相关 POSIX ACL 属性。未使用 `-no-xattrs` 消除提示；上表只陈述实际检查的权限及运行时 ACL，不承诺所有源 ACL 均被保留。

新 ISO 安装后的实际输入程序另作私有 headless 会话测量：5 次词库冷页缓存的进程就绪中位数 **56.86 ms**（57.36 / 58.35 / 56.83 / 56.74 / 56.86 ms），每次执行前词库驻留页 **0/2,079**。首次中文提交后监督＋工作进程合计 RSS **40.77 MiB**、PSS **11.59 MiB**、USS **8.25 MiB**；20 秒空闲 CPU tick 增量为 0。范围仍为进程启动，合成器已就绪，ELF／字体／硬件缓存未控制，不是整机开机耗时。原始数据为 `new-iso-ime-performance.json`；程序 SHA-256 为 `afd33fef29fc668a5e96cc4a42bc1bdcb9a89c0c068f90274766650ed693639a`，与先前宿主实验构建分别记录。

追加冷启动时有两次过早查询 QGA 的读取超时，保留在 `new-cold-{2,3}.log`；不把它们当作镜像启动失败。待代理就绪后读取状态通过，并在 `guest-ping` 就绪屏障下完成下一次冷启动核对，见 `new-{uefi,bios}-cold-3-ready.log`、`new-{uefi,bios}-cold-4.log`。

新镜像证据：`new-{uefi,bios}-live.log`、`new-{uefi,bios}-install.log`、`new-{uefi,bios}-installed.log`、`new-{uefi,bios}-reapply.log`、`new-{uefi,bios}-post-reapply.log`，均在 `build/iso-validation/`。测试仅使用新建虚拟磁盘，无宿主物理磁盘或真实账户操作。

## 构建上下文膨胀修复

原 `docker build -f docker/Dockerfile.builder .` 把仓库作为本地上下文，`.gitignore` 不会替代 `.dockerignore`。发现问题时 `build/` 约 20 GiB、`out/` 约 5.7 GiB、`.cache/` 约 2.2 GiB；测试磁盘、历史 ISO 与包缓存均会进入上传流。Dockerfile 本身没有 COPY／ADD，这些数据并不参与构建器镜像内容。

`fc2ee3c` 将调用改为 `docker build ... - < docker/Dockerfile.builder`，使用无文件系统上下文的 Dockerfile 标准输入；新增根 `.dockerignore`，也限制手工使用仓库上下文时的内容。后续 mkarchiso 仍通过原来的 bind mount 读取项目和 pacman 缓存。构建器配方及系统 Runtime 未变，不必仅为上下文修复重打上面的现有 ISO。语义见 [Docker 官方上下文说明](https://docs.docker.com/build/concepts/context/#empty-context)。

验证包含实际 Docker 客户端的打包流（发送给临时 Unix socket 收集端，没有执行镜像构建或连接宿主 Docker daemon）：新命令 tar **2,560 bytes**，仅含 `Dockerfile`；手工旧形式在忽略规则下 tar **19,456 bytes**，仅含忽略文件及 `docker/` 内两个脚本。记录为 `real-docker-stdin-context.log`、`real-docker-ignored-context.log`。`spinel_iso_builder_context` 使用 CLI 替身，带 48 GiB 逻辑稀疏产物验证真实包装脚本仅传入 1,020 字节 Dockerfile，并保持后续 volume／版本参数。

最后代码修改后的宿主 Release 全目标构建和 **35 项 CTest** 全通过：`context-fix-quiet-build.log`、`context-fix-final-test.log`。失败记录没有删除：并行两台 VM 大量解包时有 8 项应用／服务就绪超时（`context-fix-test.log`，当时 I/O 压力显著）；停止 VM 后一轮实验性 GTK3/XIM 突发仍出现预期 1,802 字符、实际空文本的旧 M11 现象（`context-fix-quiet-test.log`）。该专项单独复核通过，随后整轮 35 项通过；未修改 XIM 代码、关闭测试或放宽阈值，不将这项实验问题表述为已修复，也不把空闲环境的通过当作高 I/O 压力保证。按钮布局与 Ctrl+V 没有改动。

## 上一轮：旧镜像对照（2026-11-29）

本轮以本地 `out/spinelos-2026.11.28-x86_64.iso` 作对照。它内置输入法 **0.3.0**，系统版本错误地记录为 `0.1.0-rolling`，不能代表当前源码。镜像 SHA-256 为 `972b15407e5db344da781f08ea3a246c6f17839bec86766262a3584dfb8662d8`。下列安装／升级测试是在该 ISO 的隔离 KVM 虚拟机中执行，修复后的安装脚本和当前二进制通过只读测试共享目录传入。**这不是最新源码完整重建 ISO 的通过证明，也没有发布签名云端 OTA。**

| 项目 | 本轮结果／边界 |
| --- | --- |
| UEFI、BIOS Live 引导 | 均进入内核及 labwc；原镜像的桌面外壳崩溃，见下文 |
| UEFI + ext4 安装 | 原脚本在 70% 失败；修复脚本后完成 100%，断开光盘后从虚拟硬盘进入桌面 |
| BIOS + ext4 安装 | 修复脚本后完成 100%，断开光盘后从虚拟硬盘进入桌面 |
| 0.3.0 → 0.4.2 本地组件升级 | 真实 `spinel-ime-install --source` 事务通过；配置、测试数据、合法个人学习 WAL 保留；重启后输入服务运行 |
| 网络互斥 | 首次启动发现默认 preset 重新启用 networkd；Spinel preset 下首次启动为 NetworkManager active、networkd/iwd inactive |
| 当前外壳 Live 冷会话 | 去掉图标路径查询的异步预加载后，严格检查下连续三次重登及恢复真实电源查询后的重登通过；保留按钮样式、排列与终端快捷键 |
| 最新完整 ISO | 当时受宿主 Docker 权限限制；现已收到新镜像，最新结果见本文首节 |
| 其他安装方式 | btrfs、已有分区、双系统、Secure Boot、物理机与断电安装尚未验收 |

### 发现与修复

1. **安装 70% 退出**：未加引号的 chroot heredoc 在外层 `set -u` 下提前展开 `${subf}`。现在以参数传入时区／用户名，脚本体使用带引号的 heredoc。回归执行真实模板的外层展开及内层账户映射，旧源码会报 `subf: unbound variable`。
2. **镜像版本丢失**：以 root 读取用户所有的仓库触发 Git dubious ownership；原脚本静默降级成 `0.1.0-rolling`。`source-version.sh` 对明确选定的检出使用单次 `safe.directory`，支持 `.git` 为文件的 worktree，标注 dirty，不修改全局 Git 信任。ISO 在宿主侧计算并传入受校验的版本；本地升级共用同一实现。无版本来源时失败，不伪造版本。
3. **Live 外壳崩溃**：GTK 4.24.2 下的首个异常线程正在预加载 `printer.svg`，堆栈为 `load_icon_thread → gtk_svg_init → gtk_css_node_init → g_object_ref`，随后主线程首次显示桌面时遇到空 CSS style。应用列表只需要 `GtkIconPaintable` 的文件路径，原先多余的 `GTK_ICON_LOOKUP_PRELOAD` 会提前启动这项后台解码。去掉预加载，保持图标选择与实际绘制路径。此前移动样式初始化顺序的尝试没有解决问题，未保留。
4. **托盘启动告警**：同一 watcher 还会发送无参数的 host 注册信号；原回调无条件按 `(s)` 解包。现在先检查信号名和参数类型，避免首次启动的 GLib critical。
5. **首次开机重启用 networkd**：仅删除镜像中的 enable 链接不足以对抗初始化 machine-id 时的 vendor preset。新增 `00-spinel-network.preset`，覆盖 networkd 的新 socket 单元。升级只取消这些单元的下次开机启用，不停止当前网络；重启完成迁移。该策略随共同 Runtime 暂存路径分发。

六路核对：包清单不增加包；ISO 构建复制 airootfs 与 Runtime；安装复制 squashfs 并携带 Live 策略；`dev-deploy.sh` 和 `release-ota.sh` 继续使用 `stage-ime.sh`；`spinel-update` 与本地升级继续调用 `spinel-ime-install`。没有引回 Fcitx／Rime、第三方输入引擎或新增常驻服务。

## 输入法测量

宿主为 x86_64、Intel Core i7-8700K、Linux 7.3.6；Release 输入法 0.4.2，默认 **65,125** 词，词库 **8,515,213 bytes**。使用私有 HOME、D-Bus、headless labwc 和真实 GTK 文本框，输入 `shurufa` 并确认提交“输入法”。不会向用户桌面注入按键。

| 条件（各 5 次新进程） | 就绪中位数 | 5 次就绪耗时 ms | 最后一次输入后 RSS / PSS / USS |
| --- | --- | --- | --- |
| 宿主：词库页缓存全驻留 | 48.96 ms | 52.28 / 47.46 / 45.76 / 48.96 / 52.67 | 57.35 / 9.56 / 8.27 MiB |
| 宿主：词库页缓存确认为零 | 49.22 ms | 48.73 / 56.59 / 54.95 / 49.22 / 47.55 | 58.66 / 11.43 / 10.14 MiB |
| 安装升级后的 BIOS VM：词库页缓存确认为零 | 56.80 ms | 59.02 / 64.31 / 56.80 / 56.55 / 52.23 | 37.12 / 10.81 / 8.29 MiB |

- 就绪从创建监督进程计时，到监督进程收到工作进程的 ready 通知；合成器已就绪。**这是进程冷启动，不是固件／系统冷启动**。ELF、共享库、字体和磁盘硬件缓存未控制。词库副本放在磁盘文件系统的测试目录中；每次启动前用 `mincore` 核实驻留页：热组为 2,079/2,079，冷组每次均为 0/2,079。仅对该副本调用 `POSIX_FADV_DONTNEED`，没有清理系统全局缓存，也不保证硬件缓存已冷。`/tmp` 在部分系统是 tmpfs，早先仅请求驱逐的记录不能作为已确认冷词库的证据，保留在本地以便对照。
- 内存包含监督进程与工作进程，不包含合成器和测试编辑器。RSS 求和会重复计算共享页，PSS 为按比例分摊，USS 为 Private_Clean + Private_Dirty。使用真实输入后数据，避免只报尚未首次绘制的内存。RSS 随驻留页及系统回收波动，PSS 还受其他进程共享同一文件页的情况影响；这些短样本不构成内存峰值或长时泄漏结论。
- 最后一次在中文提交／学习防抖结束后，保持文本框焦点空闲 20 秒。三组 CPU tick 增量均为 **0**；100 Hz 计时下该窗口的分辨率约为单核 **0.05%**。这不表示长期 CPU 永远为零。机器同时承担其他工作，不能从这些短样本推出性能提升或退化。安装 VM 为 2 vCPU / 3 GiB，使用其已安装的 `/usr/local/bin/spinel-ime`，测试驱动只读传入，不是镜像的运行依赖。
- 原始记录位于 `build/iso-validation/performance-warm-verified.json`、`performance-cold-verified.json`、`performance-upgraded-bios-verified.json`；包含二进制／词库 SHA-256、逐进程内存、PID 创建时间与 CPU ticks。该目录是本地验收产物，不随系统安装。

复现（在 SpinelOS 宿主执行，已启用 GTK4 测试目标）：

```bash
python3 input-method/tests/measure_runtime.py \
  --service build/linux-amd64/spinel-ime \
  --driver build/linux-amd64/spinel-ime-perf-probe \
  --editor build/linux-amd64/spinel-ime-gtk-probe \
  --dictionary build/linux-amd64/input-method/data/system.spindict \
  --output build/ime-runtime.json --cache-directory build --runs 5 --idle-seconds 20
# 冷词库采样：增加 --evict-dictionary，并检查各次 dictionary_pages_before_exec.resident 为 0。
```

## 完整新 ISO 的复测方法

### 构建与记录来源

提交后在宿主终端执行（需要管理员权限运行 Docker）：

```bash
git pull --ff-only
sudo ./scripts/build-iso.sh
sha256sum out/spinelos-*.iso
```

记录构建提交、镜像 SHA-256、文件大小及版本。新 ISO 内的 `/etc/spinelos/version` 应对应构建提交；dirty 构建保留标记。构建成功后按以下流程验证新镜像，不用旧镜像的结果代替。

### 隔离虚拟机

`scripts/iso-vm-test.py` 需要 Linux、Python 3、QEMU system-x86_64 / qemu-img、可访问的 `/dev/kvm`；UEFI 另需一对匹配的 OVMF CODE/VARS。工具只新建自己的 32 GiB qcow2，使用固定测试磁盘序号 `SPINEL_ISO_TEST_DISK`，默认 2 vCPU / 3 GiB RAM、无网络、无宿主块设备。可选共享目录强制只读。VM 目录必须是新目录且由本用户独占。来宾需要 ISO 已内置的 qemu-guest-agent。

```bash
python3 scripts/iso-vm-test.py --run build/iso-new-uefi start \
  --iso "$ISO_PATH" --mode uefi \
  --firmware-code "$OVMF_CODE" --firmware-vars "$OVMF_VARS"
# BIOS 使用另一新目录，--mode bios，不传 OVMF 参数。
python3 scripts/iso-vm-test.py --run build/iso-new-uefi status
python3 scripts/iso-vm-test.py --run build/iso-new-uefi screenshot
```

`exec --script FILE` 把本地脚本交给测试来宾的 Bash 执行；不会在宿主执行脚本内容。先准备只读检查脚本，确认 `/etc/spinelos/version`、`spinel-ime --version`、labwc、spinel-shell、监督／工作进程、`systemctl --failed`、session.log，并查看截图。重复至少三次完整冷启动；服务仍未启动时先等就绪，不把过早查询当成失败。

安装脚本仅在确认是测试 VM、测试磁盘及 Live 环境后执行：

```bash
# 以下是交给 exec 的来宾脚本内容：
test "$(systemd-detect-virt)" = kvm
test "$(cat /sys/class/block/vda/serial)" = SPINEL_ISO_TEST_DISK
test -f /run/archiso/bootmnt/arch/x86_64/airootfs.sfs
printf '%s\n' vm-test-only | /usr/local/bin/spinel-install \
  --mode disk --disk /dev/vda --fs ext4 \
  --username iso-test --hostname spinel-iso-test --autologin true
```

```bash
python3 scripts/iso-vm-test.py --run build/iso-new-uefi exec \
  --script build/guest-install.sh --timeout 900
# 安装成功并同步后，停止 VM；复用工具创建的磁盘，断开 ISO 再启动。
python3 scripts/iso-vm-test.py --run build/iso-new-uefi stop
python3 scripts/iso-vm-test.py --run build/iso-new-uefi start --boot installed
```

若自备 QEMU 在非系统前缀中，启动及重新启动均传入相同的 `--qemu`、`--qemu-data` 和固件 ROM 参数；工具不会给宿主安装软件包。

安装后确认根文件系统来自 `/dev/vda*` 而非 archiso，账户／subuid／subgid 正确，NetworkManager active、networkd/iwd inactive，自研输入服务启动且未残留 Fcitx。重新验证中文、Ctrl+V、按钮布局，再进行升级及第二次重启。

本地验收升级包由 `./scripts/upgrade-local.sh --verify --stage-only` 生成，完成全目标构建和 CTest 后仅暂存、不安装宿主机；日常 `--stage-only` 使用默认快速构建，不代表完整测试通过。将输出目录复制进测试共享目录，以 `start --share DIRECTORY` 只读传入。来宾挂载 `mount -t 9p -o trans=virtio,ro SPINEL_TEST /run/spinel-test` 后调用包内真实 `spinel-ime-install --source`，记录升级前后版本及配置／合法 personal.log 的校验和。升级期间不向旧工作进程输入新数据；重启后再检查服务、学习数据、网络互斥和应用输入。签名 OTA、系统包／内核升级需另验，不能由组件事务代替。

## 本地证据

`build/iso-validation/` 保留原版安装失败日志、修复后 UEFI／BIOS 安装及升级日志、Live coredump 分析、实际会话重启记录、截图、构建／CTest 日志与性能 JSON。QEMU 工具和磁盘都在该目录下，均不跟踪进 Git、不进入 ISO。测试完成后用工具停止 VM，再由维护者按需要清理磁盘。

上一轮 b183727 源码在此前授权的宿主构建环境完成全目标 Release 构建与 34 项 CTest；新增账户模板、版本来源、全新 HOME 的外壳启动、已有生成样式的外壳启动回归。真实旧二进制的严格启动检查会失败，修复后二者通过。`scripts/check.sh --quick` 的 JS、脚本语法、六处清单与 Go 检查通过；QGA 命令退出 17 的负例确认验收工具保留失败状态。构建／测试日志为 `final-build.log`、`final-test.log`、`check-quick.log`。
