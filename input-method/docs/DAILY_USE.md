# 本机日用试用与验收

当前优先环境为 SpinelOS 的 labwc 会话，以及本机 Ubuntu 24.04.5 应用环境中的 Codex。主服务仍是独立软件；以下 Distrobox 命令只对应这台机器上的 Codex 安装方式，其他 Linux 系统与其他安装方式不需要它。

## 准备

开发预览安装在 `$HOME/.local/opt/spinel-ime-preview`，包含程序、说明和本机试用词库。该词库来自本机已有的外部数据，仅用于本机试用，不随公开软件包分发；尚未完成默认词库发行工作。个人学习与偏好仍保存在输入法自己的 XDG 数据、配置目录。

在宿主机的普通桌面终端执行：

```bash
prefix="$HOME/.local/opt/spinel-ime-preview"
"$prefix/bin/spinel-ime" --version
"$prefix/bin/spinel-ime" --check-environment
```

环境检查仅证明接口可见。试用前先保存工作；不要让测试程序向当前聊天或其他真实应用自动注入文字。

## 启动试用

终端 A 保持前台运行：

```bash
"$HOME/.local/opt/spinel-ime-preview/bin/spinel-ime-try" --from-fcitx
```

此命令在完成前置检查后退出当前用户的 Fcitx5，启动受监护的自研服务。它会输出日志位置；终端 A 正常退出、Ctrl+C 或启动失败时尝试恢复原后端。

Codex 已运行时，二次启动会复用旧进程，不能验证新的输入接入。先由用户正常退出当前 Codex 窗口，再在宿主机终端 B 运行：

```bash
distrobox enter -n spinel-ubuntu -- \
  "$HOME/.local/opt/spinel-ime-preview/bin/spinel-ime-ctl" \
  launch electron-wayland -- chatgpt
```

这会使用已有账户和资料目录，以原生 Wayland 输入路径打开 Codex；不需要复制账号数据，不关闭应用沙箱。可在终端 B 的另一个标签页检查：

```bash
"$HOME/.local/opt/spinel-ime-preview/bin/spinel-ime-ctl" status
```

其他 GTK 应用也可通过 `spinel-ime-ctl launch gtk-wayland -- /path/to/app` 重新启动试用。Qt 适配仍需匹配目标应用版本，参见 [运行环境](RUNTIME.md)。

## 手动验收

请在普通文本输入区手动检查：

1. 输入 `shurufa`，确认候选中的拼音完整、没有单个字母漏进正文，空格确认“输入法”。
2. 连续输入中文，紧接退格、移动光标、选择文字后替换，确认没有错位或重复。
3. Ctrl+空格和轻按 Shift 切换中英文；Shift+方向键选择文字不应切换语言。
4. 在 Codex 的不同输入区域及其他 GTK 应用之间切换，确认文字只进入当前字段。
5. 使用较长句子和日常实际语料观察候选排序、响应及卡顿，记录具体输入与应用接入方式。

缺少简拼、常用翻页键与默认词库发行仍是后续日用工作，不能以隔离测试通过代替这些体验项。服务崩溃时未确认的组合会被取消；已确认且已写入日志的学习保留。语言恢复为启动值。

## 停止与回退

在终端 A 按 Ctrl+C，或者执行：

```bash
"$HOME/.local/opt/spinel-ime-preview/bin/spinel-ime-ctl" stop
```

正常停止不会被监护进程重启，试用工具随后恢复原 Fcitx5。如要回到原有应用输入路径，退出试用方式启动的 Codex，再从原图标打开。若试用工具被强制 SIGKILL 或机器异常关闭，自动恢复不能执行，可从桌面终端运行 `fcitx5 -d`，或按原桌面方式重新启动输入法。

X11/Electron 兼容入口仍可用于专项测试，但 GTK/Xlib 在反复重连握手被打断时出现过阻塞。日用推荐范围优先固定为上述 Wayland 路径，不将 XIM 重连限制描述成已经解决。
