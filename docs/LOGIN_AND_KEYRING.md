# 登录与密码保险箱

SpinelOS 使用 labwc 和自研 Shell；gnome-keyring 是独立的 Secret Service/PAM 密码保险箱，不是 GNOME 桌面。浏览器、Electron 和其他应用通过标准 Secret Service 接口保存凭据，系统核心不按具体应用处理。

## 登录方式

新安装默认采用图形登录界面（`greetd` + `spinel-greeter` 原生 GTK4/Layer-Shell 欢迎界面）：开机在独立受限的 `labwc` 会话中输入账户名与账户密码后启动 `/usr/local/bin/start-spinel-desktop`，并在认证阶段通过 `/etc/pam.d/greetd` 自动解锁登录密钥环；TTY 仍保留 `/etc/pam.d/login` 手动登录兜底。Live ISO 继续通过 `tty1` 自动进入体验桌面；安装器仍允许用户明确开启自动登录，并说明加密凭据可能需要另行解锁。

普通升级只补齐 PAM、Greeter 与会话集成，保留用户已有的自动登录选择。要将本机明确切换为密码/图形登录，在 SpinelOS 宿主终端用普通用户运行：

    cd ~/Code/SpinelOS
    git pull --ff-only
    ./scripts/upgrade-local.sh --password-login

安装阶段会要求管理员密码。完成后保存工作并重启；升级不会重启当前 getty、退出应用或自动重启机器。已升级的系统也可单独执行：

    sudo /usr/local/bin/spinel-login-setup --password-login

此命令只配置登录与 PAM，不替代组件升级。查看模式及选项：

    spinel-login-setup --help

## 自动解锁与已有凭据

- PAM 在正常账户认证之后，用登录密码解锁或创建加密的 login 密钥环。新装系统的应用可以直接使用它。
- 进入桌面时完成 secrets/pkcs11 服务初始化，启动调用最多等待 5 秒，不通过 shell eval 解析程序输出、不从脚本获取或保存密码。
- pam_gnome_keyring 规则保持 optional：密钥环密码不匹配、服务失败时，不应阻止原有账户认证；错误账户密码仍由原 PAM 栈拒绝。
- 普通用户修改账户密码时，password PAM 阶段提供密钥环密码同步。管理员重置账户密码拿不到旧密码，不能据此解密旧密钥环。
- 现有 Default Keyring 不会被改名、删除或重新加密。切换后第一次进入桌面，它可能仍提示原密钥环密码；在 login 密钥环已解锁的前提下，输入原密码并勾选“登录时自动解锁”一类选项，将关联信息保存在加密的 login 密钥环中。之后再次重启核对。
- 该关联需要用户在系统提示中确认，不在聊天、日志、命令参数或配置文件中收集密码。仅接入 PAM 不等于任意旧密钥环已经完成关联。

机制依据：[GNOME PAM 集成说明](https://wiki.gnome.org/Projects/GnomeKeyring/Pam)。若仍选择不输入密码的自动登录，当前方案没有登录密码可用于解密，首次访问加密凭据时继续由系统提示解锁；不默认设置空密码，也不强制应用使用明文密码存储。

## 文件归属、升级与恢复

- ISO 的 `login`、`greetd` 与 `passwd` PAM 模板保留 Arch 的 `system-local-login`/`system-auth` 基础认证，再追加可选密钥环规则。
- 已安装系统使用 `spinel-login-setup`，只更新自己的标记块（覆盖 `login`、`passwd` 及存在的 `greetd`）、补充缺失的阶段，保留其他 PAM 内容；首次原文件备份在 `/etc/spinelos/login-backup/`，目录权限 `0700`。
- `--integrate` 不改变登录模式（也不会无故改写已有 `/etc/pam.d/greetd` 或关闭/开启 `greetd.service`）；`--password-login` 显式移除 `tty1` 的 `autologin.conf`、保存原副本，并在检测到 `greetd.service` 时启用 `greetd.service`（无 `greetd.service` 时回退到发行版原有的 TTY 认证登录）。发现其他自动登录 drop-in 或符号链接时拒绝自动覆盖。
- 辅助程序与 `spinel-greeter`、`spinel-greeter-session` 随共享 `scripts/manifest.env` + `stage-ime.sh` 分发，经 `spinel-ime-install` / `spinel-update` / `dev-deploy.sh` 应用；ISO、新安装、本机升级、开发部署及云端 OTA 使用同一清单。正常升级不会重新开启已关闭的自动登录。
- PAM 文件用同目录临时文件和 rename 替换，保留原权限及所有者。离线根支持预演配置，拒绝符号链接逃出目标根目录。

切换前的自动登录配置备份存在时，可以在本机终端恢复：

    sudo install -m 644 /etc/spinelos/login-backup/autologin.conf \
      /etc/systemd/system/getty@tty1.service.d/autologin.conf
    sudo systemctl daemon-reload

恢复也仅在下一次登录生效。PAM 的 login/passwd 原文件可从同一备份目录恢复；备份只首次创建，恢复前应比对后来是否有管理员新增规则。

## 验证范围

离线根回归覆盖重复应用、管理员规则保留、首次备份、模式保留／显式切换、异常标记块及符号链接、会话固定参数与禁止 eval。完整 Runtime 暂存／应用回归检查升级前后自动登录和个人密钥环文件保持不变，以及显式切换后再次升级不会开启自动登录。

真实 PAM 回归仅允许在一次性 root Docker 容器中运行：创建临时测试账户，使用私有 PAM 配置、HOME、D-Bus 和运行目录。验证错误密码拒绝、正确登录后 login 集合确实未锁定，以及管理员重置密码造成不匹配后仍允许账户认证、旧密钥环保持锁定。不会读取用户实际密钥环或尝试真实账户密码；测试结束删除临时账户和进程。

这些测试不替代本机下一次完整登录及 Default Keyring 的首次人工关联；本轮不重新制作 ISO，不发布 OTA。

2026-11-30 验证记录：最后一次代码修改后的 Docker Release 全目标构建通过；45 项 CTest 中 44 通过、1 项代理网络命名空间集成因权限跳过。真实 PAM 回归已执行，额外探针也验证了 Secret Service 先于登录启动的场景。前端 16 项、脚本语法、清单与 Go 检查通过。本机 sudo 需要交互输入密码，因此当前宿主 PAM/getty 尚未应用本轮配置。
