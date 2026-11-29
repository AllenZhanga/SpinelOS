# 托盘恢复与单实例应用启动

## 顶栏重启后的恢复

Spinel Shell 继续提供 `org.kde.StatusNotifierWatcher`，不会增加额外托盘守护进程或空闲轮询。

取得 watcher 名称后，异步枚举现有的 `org.kde.StatusNotifierItem-*` 和 `org.freedesktop.StatusNotifierItem-*` 服务，在 `/StatusNotifierItem` 验证接口属性后恢复图标。应用稍后取得这些名称时也会被发现；不激活尚未启动的服务。其他自定义对象路径仍通过标准的 `RegisterStatusNotifierItem` 注册，应用可在 watcher 恢复后重新注册。

本地 watcher 使用唯一连接名和对象路径去重，避免主动发现与应用重注册产生两个图标。名称所有者消失／切换时移除旧对象；重启代数和名称版本阻止旧异步应答污染新会话。若会话已有其他 watcher，则注册为 host，继续读取其标准注册列表。

## 飞书退出码 34

本机飞书 `7.72.23-0` 保持运行时，直接执行飞书以及经 Distrobox 桌面入口再次启动，均复现立即退出 34。仅跟踪新启动的进程，观察到它连接当前 profile 的 `SingletonSocket`，发送 `START`，收到三字节 `ACK`，然后调用 `exit_group(536870946)`，即 `0x20000022`。Linux `waitpid` 暴露低 8 位，因此桌面收到 34。这是本次已确认的单实例交接路径；不能按通用 Chromium 退出码表猜测飞书私有返回值，也不将所有 34 视为成功。

## 独立应用启动适配层

应用规则已从 C++ 桌面核心移除。`app-launch/` 是可单独安装、测试和移除的项目，只要求 Linux、procfs 与 Python 3.10+，不依赖 GTK、labwc、输入法或 Spinel Shell。具体运行方式与规则格式见 [app-launch/README.md](../app-launch/README.md)。

Shell 只查找通用的 `spinel-app-launch` 命令，存在时按 argv 数组把普通桌面应用启动交给它，不存在时仍直接启动。核心不读取适配配置，不识别应用名称、profile 或私有退出码；通用进程监控继续严格处理非零退出码和信号。

飞书规则仅在外部 `app-launch/adapters/feishu.json`。独立启动器根据受支持的命令、同账户／主机的默认 profile，以及启动前后稳定的实例锁、cookie、可执行程序和 PID 启动时间判断已验证的交接；只有此时才转换为标准成功 0。冷启动、失效锁、实例变化、未知包装／参数、HOME／profile 覆盖、其他错误和崩溃不会被放行。

没有匹配规则或现存实例证据时直接 exec 原程序，不增加常驻 Python 进程；匹配的交接短暂等待子进程并转发终止与崩溃信号。规则损坏不会拖垮其他应用。运行时不跟踪系统调用或读取聊天内容，也不改写用户 `.desktop` 文件。

## 验证

`spinel_tray_recovery` 继续在私有 HOME 和 D-Bus 下验证已有／稍后出现的托盘、重复注册、名称释放／接替、连续重启、旧请求和外部 watcher 共存与接管；本轮通用托盘实现未改动。

`spinel_app_launch_adapters` 独立验证私有实例交接、冷启动／失效锁、实例变化、原始 argv／退出码、信号保真及转发、坏配置隔离、无匹配时 exec、自身独立安装和核心无应用特判的边界。核心回归保留通用退出码 34 的失败检查。

独立组件经共享 `stage-ime.sh` 分发，离线安装白名单与 ISO 权限同步；本机升级、开发部署及现有更新消费共享 payload，不另起一套分发路径。Python 已由现有 UMU 运行依赖提供。不修改按钮布局、Ctrl+V、输入法源码或 OTA 协议，不发布 OTA。

最后一次源码修改后，在独立源码快照中完成宿主机 Release 全目标构建，40 项 CTest 全部通过（119.80 秒），包括独立适配层的 13 个用例、安装包暂存／离线安装及 GTK／Qt／Electron 回归。前端、脚本、部署清单和 Go 检查也通过。真实飞书经独立命令重复启动返回标准成功 0，已有实例保持运行。本轮未重制 ISO、未安装到当前系统或发布 OTA；其他会话的改动不纳入本次提交。
