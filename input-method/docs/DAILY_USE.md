# 本机日用试用与验收

当前优先环境为 SpinelOS 的 labwc 会话，以及本机 Ubuntu 24.04.5 应用环境中的 Codex。主服务仍是独立软件；以下 Distrobox 命令只对应这台机器上的 Codex 安装方式，其他 Linux 系统与其他安装方式不需要它。

## 准备

0.3.0 预览安装在 `$HOME/.local/opt/spinel-ime-preview-0.3.0`，与已运行的旧版本分开，避免在打字过程中替换程序。公开软件包默认附带 Apache-2.0 的 65,125 条词库及其来源文件。本机预览保留原先 552,180 条私有试用数据，并离线重建 v2 简拼索引；该本机数据不进入公开包。目录内 `LOCAL-TRIAL-DATA.txt` 标明区别。个人学习与偏好仍使用原有 XDG 数据、配置目录。

切换前在旧试用终端按 Ctrl+C，再运行新版本的试用命令。没有退出旧服务时，新试用会拒绝争抢输入设备。升级不替用户关闭 Codex 或飞书，也不清理账号和个人学习。

在宿主机的普通桌面终端执行：

```bash
prefix="$HOME/.local/opt/spinel-ime-preview-0.3.0"
"$prefix/bin/spinel-ime" --version
"$prefix/bin/spinel-ime" --check-environment
```

环境检查仅证明接口可见。试用前先保存工作；不要让测试程序向当前聊天或其他真实应用自动注入文字。

## 启动试用

终端 A 保持前台运行：

```bash
"$HOME/.local/opt/spinel-ime-preview-0.3.0/bin/spinel-ime-try" --from-fcitx
```

此命令在完成前置检查后退出当前用户的 Fcitx5，启动受监护的自研服务。它会输出日志位置；终端 A 正常退出、Ctrl+C 或启动失败时尝试恢复原后端。

Codex 已运行时，二次启动会复用旧进程，不能验证新的输入接入。先由用户正常退出当前 Codex 窗口，再在宿主机终端 B 运行：

```bash
distrobox enter -n spinel-ubuntu -- \
  "$HOME/.local/opt/spinel-ime-preview-0.3.0/bin/spinel-ime-ctl" \
  launch electron-wayland -- chatgpt
```

这会使用已有账户和资料目录，以原生 Wayland 输入路径打开 Codex；不需要复制账号数据，不关闭应用沙箱。可在终端 B 的另一个标签页检查：

```bash
"$HOME/.local/opt/spinel-ime-preview-0.3.0/bin/spinel-ime-ctl" status
```

其他 GTK 应用也可通过 `spinel-ime-ctl launch gtk-wayland -- /path/to/app` 重新启动试用。Qt 适配仍需匹配目标应用版本，参见 [运行环境](RUNTIME.md)。

## 手动验收

请在普通文本输入区手动检查：

1. 输入 `shurufa`，确认候选中的拼音完整、没有单个字母漏进正文，空格确认“输入法”。
2. 连续输入中文，紧接退格、移动光标、选择文字后替换，确认没有错位或重复。
3. Ctrl+空格和轻按 Shift 切换中英文；Shift+方向键选择文字不应切换语言。
4. 在 Codex 的不同输入区域及其他 GTK 应用之间切换，确认文字只进入当前字段。
5. 输入 `nh`、`srf`、`zg` 检查简拼候选；`zg` 有“这个／中国”等歧义，数字选词后应学习到本人的选择。输入 `shi` 后按 `=`、`-` 翻页并选词；空组合和英文状态的 `-=` 仍是原符号。
6. 使用较长句子和日常实际语料观察候选排序、响应及卡顿，记录具体输入与应用接入方式。

简拼、常用翻页键和默认词库已纳入 0.3.0；覆盖规模、歧义排序和实际应用日用体验仍需持续调优。不能以隔离测试通过代替真实界面验收。服务崩溃时未确认的组合会被取消；已确认且已写入日志的学习保留。语言恢复为启动值。

## 停止与回退

在终端 A 按 Ctrl+C，或者执行：

```bash
"$HOME/.local/opt/spinel-ime-preview-0.3.0/bin/spinel-ime-ctl" stop
```

正常停止不会被监护进程重启，试用工具随后恢复原 Fcitx5。如要回到原有应用输入路径，退出试用方式启动的 Codex，再从原图标打开。若试用工具被强制 SIGKILL 或机器异常关闭，自动恢复不能执行，可从桌面终端运行 `fcitx5 -d`，或按原桌面方式重新启动输入法。

X11/Electron 兼容入口仍可用于专项测试，但 GTK/Xlib 在反复重连握手被打断时出现过阻塞。日用推荐范围优先固定为上述 Wayland 路径，不将 XIM 重连限制描述成已经解决。

## 飞书的接入差异

本机飞书来自同一个 Ubuntu 应用环境。2026-11-28 检查到其旧图标启动的是 X11/XWayland 窗口；原生 Wayland 预览包没有启用 XIM，因而该窗口不能取得中文输入。用户从托盘完全退出后，使用以下原生 Wayland 入口重新打开，已反馈能正常输入中文：

```bash
distrobox enter -n spinel-ubuntu -- \
  "$HOME/.local/opt/spinel-ime-preview-0.3.0/bin/spinel-ime-ctl" \
  launch electron-wayland -- /usr/bin/bytedance-feishu-stable
```

本机用户桌面入口 `~/.local/share/applications/spinel-ubuntu-bytedance-feishu.desktop` 已改为同等的 Wayland 环境及三个启动参数。图标直接启动飞书，不依赖控制服务查询；旧入口备份在 `~/.local/state/spinel-ime/launcher-backups/`。这只是本机配置，不把 Distrobox、飞书或固定账户路径加入输入引擎。

若 Distrobox 重新导出图标覆盖此配置，可在对应用户入口的 `Exec=` 中保留原命令和 `%U`，在容器内部加上 `env -u GTK_IM_MODULE_FILE -u SPINEL_IME_GTK3_DIRECT_KEYS -u XMODIFIERS GDK_BACKEND=wayland GTK_IM_MODULE=wayland`，并向飞书传入 `--ozone-platform=wayland --enable-wayland-ime --wayland-text-input-version=3`。必须彻底退出旧进程后重新启动才生效。

这份反馈确认本机当前版本的飞书可走 Wayland，不代表所有版本或飞书的所有编辑区域都完成回归。XIM/Qt 兼容层保持实验范围，不为其他系统扩大投入。

## Fcitx 的退出条件

自研服务的转换、学习、候选窗和词库编译均不依赖 Fcitx/Rime。系统默认后端及回退组件暂时保留，待 Codex、飞书与常用原生应用的持续日用验收、会话默认启动和故障回退方案完善后，再统一切换与删除旧包、Rime 同步逻辑及仅被旧实现使用的依赖。

本轮交付为独立包与用户前缀试用。已核对六条生产路径：packages.custom、ISO 构建、装机、热部署、OTA 打包、OTA 更新均仍使用原默认配置；不单独切换某一路径，不将本机预览安装说成系统 OTA 发布。
