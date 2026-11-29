# 托盘恢复与单实例应用启动

## 顶栏重启后的恢复

Spinel Shell 继续提供 `org.kde.StatusNotifierWatcher`，SNI 恢复不增加额外托盘守护进程或空闲轮询。

取得 watcher 名称后，异步枚举现有的 `org.kde.StatusNotifierItem-*` 和 `org.freedesktop.StatusNotifierItem-*` 服务，在 `/StatusNotifierItem` 验证接口属性后恢复图标。应用稍后取得这些名称时也会被发现；不激活尚未启动的服务。其他自定义对象路径仍通过标准的 `RegisterStatusNotifierItem` 注册，应用可在 watcher 恢复后重新注册。

本地 watcher 使用唯一连接名和对象路径去重，避免主动发现与应用重注册产生两个图标。名称所有者消失／切换时移除旧对象；重启代数和名称版本阻止旧异步应答污染新会话。若会话已有其他 watcher，则注册为 host，继续读取其标准注册列表。

## Wine 与旧式 XEmbed 托盘

Shell 内置 XEmbed 宿主，与现有 SNI 图标共用顶栏托盘区。仅在 Xwayland 的 `_NET_SYSTEM_TRAY_Sn` 没有所有者时注册，不抢占其他托盘。Wine 收到标准 `MANAGER` 通知后会重新注册已有图标，因此已运行的 Windows 程序无需重启，Wine 自带的独立小托盘窗口也可以退出显示。

只接收主动请求停靠且声明 `_XEMBED_INFO` 的小尺寸窗口，不接管启动器主窗口。图像由 XComposite 捕获，XDamage 变化合并更新原有 GTK 绘图控件；没有 WebKit、额外守护进程或应用特判。X11 连接／托盘所有权每两秒检查一次，以兼容稍后启动或重启的 Xwayland。

顶栏转发左、中、右键及滚轮，原生菜单继续由 Windows 程序提供。转发时临时把图标输入区域放在顶栏点击位置；只有确认指针仍在目标图标中时才使用 XTest，否则使用定向事件，避免点击落入其他应用。后台承载窗口不显示到 Dock，平时不占用输入区域。

停靠图标加入 X11 SaveSet。Shell 正常退出或异常终止时将它们交还 X11，由 Wine 恢复自己的托盘；不关闭应用窗口、不结束 `explorer.exe`，也不修改 Windows 兼容程序的引擎、prefix、注册表或 Steam 兼容配置。

桥接代码只编入现有 `spinel-shell`，XCB 扩展由现有 `libxcb` 提供，无新增安装产物或运行时配置。ISO、装机、开发部署及 OTA 继续分发同一个 Shell 二进制。Docker 的 `xorg-server-xvfb` 仅用于私有测试显示，不加入系统镜像包清单。

## 飞书退出码 34

本机飞书 `7.72.23-0` 保持运行时，直接执行飞书以及经 Distrobox 桌面入口再次启动，均复现立即退出 34。仅跟踪新启动的进程，观察到它连接当前 profile 的 `SingletonSocket`，发送 `START`，收到三字节 `ACK`，然后调用 `exit_group(536870946)`，即 `0x20000022`。Linux `waitpid` 暴露低 8 位，因此桌面收到 34。这是本次已确认的单实例交接路径；不能按通用 Chromium 退出码表猜测飞书私有返回值，也不将所有 34 视为成功。

## 独立应用启动适配层

应用规则已从 C++ 桌面核心移除。`app-launch/` 是可单独安装、测试和移除的项目，只要求 Linux、procfs 与 Python 3.10+，不依赖 GTK、labwc、输入法或 Spinel Shell。具体运行方式与规则格式见 [app-launch/README.md](../app-launch/README.md)。

Shell 只查找通用的 `spinel-app-launch` 命令，存在时按 argv 数组把普通桌面应用启动交给它，不存在时仍直接启动。核心不读取适配配置，不识别应用名称、profile 或私有退出码；通用进程监控继续严格处理非零退出码和信号。

飞书规则仅在外部 `app-launch/adapters/feishu.json`。独立启动器根据受支持的命令、同账户／主机的默认 profile，以及启动前后稳定的实例锁、cookie、可执行程序和 PID 启动时间判断已验证的交接；只有此时才转换为标准成功 0。冷启动、失效锁、实例变化、未知包装／参数、HOME／profile 覆盖、其他错误和崩溃不会被放行。

没有匹配规则或现存实例证据时直接 exec 原程序，不增加常驻 Python 进程；匹配的交接短暂等待子进程并转发终止与崩溃信号。规则损坏不会拖垮其他应用。运行时不跟踪系统调用或读取聊天内容，也不改写用户 `.desktop` 文件。

## 验证

`spinel_tray_recovery` 继续在私有 HOME 和 D-Bus 下验证已有／稍后出现的托盘、重复注册、名称释放／接替、连续重启、旧请求和外部 watcher 共存与接管；本轮通用托盘实现未改动。

`spinel_xembed_tray` 在独立 Xvfb 显示中验证托盘所有权、不误接管普通窗口、透明／不透明图像、点击、图像更新、隐藏／恢复、宿主重启、所有权交接和异常退出后的 SaveSet 恢复；保留模拟应用主窗口。没有 Xvfb 时不注册该集成测试。

XEmbed 增量完成后，Docker Release 全目标构建通过，35 项 CTest 中 34 项通过，代理路由集成测试因环境条件跳过。另用独立临时 prefix 中的 Win32 `Shell_NotifyIcon` 测试程序验证真实 Wine 右键回调及原生菜单。真实桌面验收中，外壳热重启后显示原有米哈游托盘图标，小窗口不再显示；启动器及其 `explorer.exe` 进程保持运行，既有 Windows 应用配置文件哈希未变化。本机升级安装的 Shell 与已验证的构建产物校验一致；本次未发布 OTA。

`spinel_app_launch_adapters` 独立验证私有实例交接、冷启动／失效锁、实例变化、原始 argv／退出码、信号保真及转发、坏配置隔离、无匹配时 exec、自身独立安装和核心无应用特判的边界。核心回归保留通用退出码 34 的失败检查。

独立组件经共享 `stage-ime.sh` 分发，离线安装白名单与 ISO 权限同步；本机升级、开发部署及现有更新消费共享 payload，不另起一套分发路径。Python 已由现有 UMU 运行依赖提供。不修改按钮布局、Ctrl+V、输入法源码或 OTA 协议，不发布 OTA。

最后一次源码修改后，在独立源码快照中完成宿主机 Release 全目标构建，40 项 CTest 全部通过（119.80 秒），包括独立适配层的 13 个用例、安装包暂存／离线安装及 GTK／Qt／Electron 回归。前端、脚本、部署清单和 Go 检查也通过。真实飞书经独立命令重复启动返回标准成功 0，已有实例保持运行。本轮未重制 ISO、未安装到当前系统或发布 OTA；其他会话的改动不纳入本次提交。
