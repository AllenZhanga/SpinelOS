# SpinelOS 默认输入法与日用验收

SpinelOS 现在以自研输入法作为唯一系统默认后端。引擎仍可独立构建、安装，不依赖 Spinel 桌面、Fcitx 或 Rime。当前日用重点为 labwc 原生 Wayland，以及本机 Codex 和飞书。

## 从仓库升级当前系统

在 **SpinelOS 宿主机终端**执行，不要在 Ubuntu/Distrobox 内执行：

```bash
cd "$HOME/Code/SpinelOS"
git pull --ff-only
./scripts/upgrade-local.sh
sudo reboot
```

脚本先以普通用户编译全部目标并运行 CTest，随后才请求 sudo 安装已经校验的文件。它安装新的桌面组件、设置界面、输入服务、授权默认词库和会话启动脚本，再用一笔依赖检查事务卸载 Fcitx5 及其旧插件。失败会中止，不强制绕过包依赖检查；重启命令只有在升级成功后执行（一次粘贴可用 `&&` 连接命令）。没有其他包依赖的 yaml-cpp 也会移除。

用户配置和学习数据不删除。旧 Fcitx 用户词库留在磁盘，但旧程序不再作为回退启动。系统服务明确使用 `/usr/local/share/spinel-ime/system.spindict` 中公开可分发的 65,125 条默认词库，不依赖过去用户前缀里的私有试用词库；已有自研个人学习继续使用原 XDG 数据目录。

只构建、测试、暂存而不升级系统，可执行 `./scripts/upgrade-local.sh --stage-only`。它输出已校验的临时打包目录，用于审查。需要系统现有 CMake、C++20 工具链和桌面开发库；该入口面向当前 SpinelOS 宿主机，不是其他发行版的安装器。

## 启动、重启与诊断

登录 labwc 后，`spinel-ime-session` 独立拉起 `spinel-ime --supervise`，桌面外壳启动时也会检查缺失的输入服务。会话锁防止重复启动；重启先正常停止旧实例，等待释放控制名称及锁后再启动。当前用户仍驻留的旧 Fcitx 进程会在迁移会话中退出，旧用户桌面自启被屏蔽，保留原文件备份。

```bash
/usr/local/bin/spinel-ime --version
/usr/local/bin/spinel-ime-ctl status
/usr/local/bin/spinel-ime-session --restart
```

`status` 应显示 `running`、`xim=0` 和当前词库条数。当前只把原生 Wayland 作为默认接入，不将 X11 或其他桌面的实验适配列入已完成范围。

日志默认位于 `$XDG_STATE_HOME/spinel-ime/session.log`（默认 `~/.local/state/spinel-ime/session.log`），由原生监护进程写入并轮转：当前文件和 `.1`、`.2` 各至多 1 MiB，旧大日志迁移时保留末尾，权限为 0600，不跟随日志符号链接。配置和个人学习分别遵循 `XDG_CONFIG_HOME/spinel-ime/config.conf` 与 `XDG_DATA_HOME/spinel-ime/personal.log`。不要在服务持有个人日志锁时运行另一个写入实例。

0.4.1 对明确的临时 Wayland／D-Bus 连接故障和就绪超时做有限退避重试；配置错误、协议缺失和席位占用停止，不抢占其他输入法。正常退出不提醒；最终启动失败或异常重启超限时，尝试通过 freedesktop 通知服务提醒一次，可使用设置中已有的重启按钮。通知服务不可用不会阻塞恢复或启动桌面组件。

系统设置保留每页候选数、Shift 开关、试写和重启入口；顶栏可切换中英文。旧 Rime 下载、简繁切换和引擎选择入口已经删除，不再维护双后端配置。

## Codex 与飞书

两者均已由用户确认可通过原生 Wayland 输入。本机 Ubuntu 应用环境只是应用的安装方式，不是引擎依赖。对应用户桌面图标已使用 Wayland 环境与参数，旧入口备份在 `~/.local/state/spinel-ime/launcher-backups/`。从托盘完全退出旧进程后重新打开，参数才会生效；不更换账户资料目录或禁用应用沙箱。

在同样的本机安装方式下，也可手动启动：

```bash
distrobox enter -n spinel-ubuntu -- /usr/bin/env \
  -u GDK_BACKEND -u GTK_IM_MODULE \
  -u GTK_IM_MODULE_FILE -u SPINEL_IME_GTK3_DIRECT_KEYS -u XMODIFIERS \
  chatgpt --ozone-platform=wayland --enable-wayland-ime --wayland-text-input-version=3
```

飞书将最后一行的 `chatgpt` 替换为 `/usr/bin/bytedance-feishu-stable`。Distrobox 重新导出图标时可能覆盖用户入口，届时需保留这组参数。

Electron 的原生 Wayland 输入使用 Chromium 参数，不应强制设置 `GTK_IM_MODULE=wayland` 或 `GDK_BACKEND=wayland`，否则会议等使用不同 GTK 显示路径的子进程可能崩溃。独立启动适配层会按配置清除飞书入口中遗留的 GTK 覆盖，Shell 核心不包含应用特判。容器中会议与共享的依赖、诊断及实测步骤见 [会议与屏幕共享回归](../../docs/FEISHU_MEETING_REGRESSION.md)。

## 手动验收与反馈

1. 输入 `shurufa` 并确认“输入法”，检查拼音完整，没有单个字母落进正文。
2. 输入 `nh`、`srf`、`zg` 检查简拼，再试 `shurf`、`shurfa` → 输入法和 `zhongg` → 中国。`zg`／`zhg` 有“这个／中国”等歧义，按数字选择后检查学习效果；混拼选择以原始拼写学习。
3. 输入 `shi` 后按 `=`、`-` 翻页；空组合和英文状态的 `-=` 应保留原符号。
4. 检查连续输入、紧接退格、移动光标、选择替换和应用间切换，记录异常的原始拼音与操作顺序。
5. 检查 Shift、Ctrl+Space、Shift+方向键、数字、标点，以及密码框不产生候选或学习。
6. 重启或重新登录后从原图标打开应用，确认无需终端试用命令；在设置中重新启动输入法，确认日用能够恢复。

请同时提供应用名称、具体输入与操作、是否重启后复现，以及相关输入服务日志。请先检查日志并隐藏账号等个人信息。

未确认的组合在服务崩溃后取消，不回放和学习；已写入的学习保留。默认词库覆盖与歧义排序仍会继续改善，当前未实现词内任意全拼／简拼混排。

## 发布与 ISO 范围

ISO、硬盘装机、热部署、OTA、本机升级共同分发自研服务与授权词库，包清单不再包含 Fcitx/Rime 后端或 yaml-cpp。独立软件包的安装行为不因此强制修改其他系统的桌面会话。

本机源码升级不依赖 OTA 签名，也不修改 OTA 信任密钥。云端 OTA 仍需发布机原有签名配置；不能用源码推送代替一次签名发布。完整 ISO 仍通过 `./scripts/build-iso.sh` 构建。

0.4.1 首启最多尝试六次，退避覆盖约 6.2 秒，总初始化期限 10 秒；与运行期崩溃重启配额分开。遇到拒收中文或不回报状态的输入框，提交等待最多 500ms 后放行后续按键，无需切走焦点。若日志历史轮转失败，继续使用可用描述符重建当前日志并写入说明，保持大小上限；本份旧记录可能被舍弃，故障解除后再次轮转可恢复正常历史保留。

0.4.2 修复粘贴后立即输入中文或英文的跨通道顺序问题。剪贴板操作仍交给应用；在没有状态回报时，后续输入可能等待最多 500ms，避免无限阻塞。常用 `lve/nve` 可匹配词库中的 `lue/nue`，完整拼音优先于简拼，已确认的个人选词仍可提升排序。

升级后可在 Codex、飞书的新草稿及 Spinel Terminal 中检查：输入 `shu` 后粘贴，再立即输入 `shurufa` 并选词；粘贴后紧接英文；在 `A🙂B` 中替换表情或在它后面插入中文；快速退格重输、切换输入框后检查旧字段。终端还应检查 Ctrl+C 无选区时仍发送中断、有选区时复制，Ctrl+V 与 Ctrl+Shift+V 均粘贴。自动测试使用私有编辑器及实际终端，不操作登录后的 Codex／飞书或真实桌面剪贴板；应用各自编辑器仍需实测，不把模型回归表述为所有应用版本均已验收。

## 0.5.0 中英文混输

中文模式中可直接输入 `nvidia`、`amd`、`intel`、`token` 并选英文候选；不用切换模式。`toke` 可补全 `token`，Enter 仍按原样输出 `toke`。已有明确中文匹配时保留中文首位，英文排在其后；常选的英文可逐渐提升。具体大小写、词库、自定义路径和当前范围见 [中英文混输](MIXED_INPUT.md)。
