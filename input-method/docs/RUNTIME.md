# 运行环境与支持范围

## 当前支持状态

| 环境 | 当前状态 |
| --- | --- |
| SpinelOS / labwc 0.20.3 / Linux x86_64 | 当前主要验证环境；原生输入链路已测试，整体仍为开发预览版 |
| 其他发行版上的 labwc | 可独立构建；尚未逐一完成发行版和版本组合验收 |
| 其他 Wayland 合成器，包括 GNOME、KDE | 尚未完成适配与验收，不承诺安装后即可使用 |
| 纯 X11 会话 | 当前主服务仍需要 Wayland，不能仅凭 XIM 代码宣称支持纯 X11 桌面 |
| ARM64 / musl / 非 Linux | 尚未验证；当前构建入口仅接受 Linux |

输入服务不检查 `SpinelOS` 桌面名称，不调用 Spinel Shell 或系统设置，不要求 Arch、pacman、systemd、Fcitx 或 Rime。Spinel 桌面只是可选的控制接口客户端，删除它不会移除输入服务的转换能力。

## Wayland 与会话要求

基础后端要求当前连接能访问：

- `zwp_input_method_manager_v2`：输入法注册、预编辑、提交与焦点。
- `zwp_virtual_keyboard_manager_v1`：转发未消费的按键。
- `wl_compositor`、`wl_shm`（版本 ≥ 1）、`wl_seat`（版本 ≥ 5）：候选窗绘制与输入设备。

应用与合成器之间也需要可用的文本输入接入；当前主要验证 `text-input-v3` 链路。合成器可以限制协议访问权限，且同一 seat 只能有一个输入法对象。因此仅看到协议名仍不足以证明可以注册或适配所有应用。[输入法协议](https://raw.githubusercontent.com/swaywm/wlroots/master/protocol/input-method-unstable-v2.xml)、[虚拟键盘协议](https://raw.githubusercontent.com/swaywm/wlroots/master/protocol/virtual-keyboard-unstable-v1.xml)

普通桌面会话应提供 `WAYLAND_DISPLAY` 与 `XDG_RUNTIME_DIR`。偏好控制默认需要用户会话 D-Bus；`--no-control` 可关闭此项。运行时不需要 root；不要通过 sudo 启动输入服务。

## 基础依赖

| 项目 | 配置要求 | 用途 |
| --- | --- | --- |
| Linux C/C++ 运行库与 C++20 编译器 | 构建工具支持 C++20 | 转换、持久化及进程 |
| CMake / pkg-config | CMake ≥ 3.20 | 仅构建时需要 |
| Wayland client / scanner | client ≥ 1.20；scanner 仅构建时需要 | Wayland 连接与协议生成 |
| wayland-protocols | 包含稳定 xdg-shell、text-input-v3 XML | 仅构建时需要 |
| xkbcommon | ≥ 1.0 | 键盘布局与修饰键 |
| GLib/GIO | ≥ 2.66 | 主循环、D-Bus、文件事件 |
| Cairo / PangoCairo | Cairo 由 PangoCairo 引入；Pango ≥ 1.48 | 候选窗绘制与排版 |
| Fontconfig 与中文字体 | Fontconfig ≥ 2.13 | 字体发现与中文显示 |

这些是构建配置要求，不代表已经验收所有最低版本组合。目前本机使用 Wayland 1.26.0、xkbcommon 1.13.2、GLib 2.90.2、Pango 1.58.2、Fontconfig 2.18.4、glibc 2.44。发行版原生构建应使用本发行版的开发包和 ABI。

基础服务不链接 GTK、Qt、WebKit、VTE 或 Spinel 桌面库。安装器不会为了输入法要求安装整套桌面软件。

## 可选应用适配

### GTK

GTK3/4 原生 Wayland 编辑器已进行隔离回归。应用若被全局 `GTK_IM_MODULE` 强制绑定到另一个输入框架，需要重新启动并选择其原生 Wayland 输入上下文；仅停止旧服务不会替换已经加载进应用的模块。

`SPINEL_IME_BUILD_GTK3=ON` 构建可选的 GTK3 适配模块，依赖 GTK3 的公共输入法接口和系统内置的 XIM/Wayland 传输。转换仍由自研服务完成。X11 路径依赖启用 XIM 的服务，并通过应用声明的输入用途处理密码、PIN 等直通字段。未声明字段用途的应用不能获得这一适配保证。

GTK3 模块安装后需使用目标系统的 `gtk-query-immodules-3.0` 更新模块缓存；自定义用户前缀可生成独立缓存并通过 `GTK_IM_MODULE_FILE` 指定。不要将 GTK3 的模块设置直接套到 GTK4。本机 GTK4 4.24.2 没有内置 XIM 模块，GTK4/X11 接入尚未实现。

### Qt6

`SPINEL_IME_BUILD_QT6=ON` 构建可选的原生 Wayland 输入模块，需要 Qt6 GuiPrivate 开发文件。模块使用 QPA 私有接口，**必须按目标应用实际使用的 Qt 版本重新构建**，不可把本机 Qt 6.12.1 的模块复制给另一 Qt ABI 的应用。

默认安装到安装前缀的 `lib/qt6/plugins/platforminputcontexts`，实际相对库目录由 GNUInstallDirs 决定；`SPINEL_IME_QT6_PLUGIN_DIR` 可调整。自定义前缀需让 Qt 的插件搜索路径包含对应 `qt6/plugins` 目录。应用通过 `QT_IM_MODULE=spinel` 选择模块，当前只支持 Wayland；Qt5、Qt XCB 尚未完成。

### XIM / XWayland

`SPINEL_IME_BUILD_XIM=ON` 构建实验性 XIM 前端，额外需要 XCB、xkbcommon-x11 和 Cairo-XCB。服务需显式添加 `--xim`，当前仍与 Wayland 后端一起运行，不是纯 X11 服务。

XIM 客户端通过 `XMODIFIERS=@im=spinel` 选择服务。协议本身缺少可靠的密码类型提示，因此此路径不进行个人学习；需要工具包适配或应用明确禁用组合，不能对所有旧应用承诺自动识别密码框。Xlib 测试探针已回归，真实应用兼容仍在推进。

### Electron / Chromium

已在隔离的本机 Electron 运行时中验证 textarea、contenteditable 及受控编辑器。该结果不代替真实 Codex 日用验收。应用需要使用可用的 Wayland 文本输入路径，具体启动设置取决于应用携带的 Chromium/Electron 版本。

## 附加测试选项

```bash
cmake -S . -B build-tests \
  -DSPINEL_IME_TEST_GTK4=ON -DSPINEL_IME_TEST_GTK3=ON \
  -DSPINEL_IME_TEST_QT6=ON -DSPINEL_IME_BUILD_XIM=ON
```

附加测试要求相应 GTK/Qt 开发包；Xlib 探针还需要 X11 开发库及可用的 XWayland。Electron 回归通过 `SPINEL_IME_ELECTRON_PROBE` 接收测试启动器，完整词库压力回归通过 `SPINEL_IME_TEST_DICTIONARY` 指定外部编译词库。所有输入注入测试运行在私有 headless labwc，会话 D-Bus、配置和运行目录独立于用户实际桌面。

## SpinelOS 集成边界

SpinelOS 可以将本目录作为 CMake 子项目构建，并链接小型控制客户端供顶栏与设置使用。集成构建默认不安装输入法文件，避免在生产切换尚未验收时与现有部署清单不一致；独立构建默认启用安装。

此阶段没有变更 SpinelOS 的默认输入后端、自启或 OTA。后续切换需要同步核对系统包、ISO 构筑、安装器、热部署、OTA 打包和设备更新六条路径。独立软件的运行与安装不依赖这六条 SpinelOS 专用路径。
