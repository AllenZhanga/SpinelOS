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

### 可选云端语音输入

语音默认关闭，启用时额外需要 Python 3 标准库、PipeWire 的 `pw-record`、可用麦克风与所选服务的 HTTPS 网络访问和 API Key。`spinel-ime-speech` 必须与 `spinel-ime` 安装在同一二进制目录。独立 Arch 包将 `python`、`pipewire` 声明为可选依赖；源码／TGZ 安装需自行准备，普通拼音输入不依赖语音 worker。

首版只支持原生 Wayland 文本输入链路，密码及已声明的敏感字段不录音，不承诺 XIM 应用支持语音。具体配置、凭证存储边界与测试范围见 [云端语音输入](../README.md#云端语音输入第一版)。

## 可选应用适配

### GTK

GTK3/4 原生 Wayland 编辑器已进行隔离回归。应用若被全局 `GTK_IM_MODULE` 强制绑定到另一个输入框架，需要重新启动并选择其原生 Wayland 输入上下文；仅停止旧服务不会替换已经加载进应用的模块。

桌面会话和原生外壳不再全局设置 `GTK_IM_MODULE=wayland`，由 GTK 按实际显示后端自动选择输入上下文。Steam 的 XWayland/GTK3 界面若继承该强制值，会在 `im-wayland.so` 中调用不属于 Wayland 的显示对象并崩溃，表现为界面不断重启。D-Bus 激活环境也清除遗留模块覆盖；仅明确选择原生 Wayland 的应用级启动模式仍可设置该值。原生 GTK 编辑器的隔离回归使用自动选择验证中文输入。

`SPINEL_IME_BUILD_GTK3=ON` 构建可选的 GTK3 适配模块，依赖 GTK3 的公共输入法接口和系统内置的 XIM/Wayland 传输。转换仍由自研服务完成。X11 路径依赖启用 XIM 的服务，并通过应用声明的输入用途处理密码、PIN 等直通字段。未声明字段用途的应用不能获得这一适配保证。

GTK3 模块安装后需使用目标系统的 `gtk-query-immodules-3.0` 更新模块缓存；自定义用户前缀可生成独立缓存并通过 `GTK_IM_MODULE_FILE` 指定。不要将 GTK3 的模块设置直接套到 GTK4。本机 GTK4 4.24.2 没有内置 XIM 模块，GTK4/X11 接入尚未实现。

### 用户前缀的 GTK3 / XWayland 构建示例

在独立源码目录中执行，目标系统需提供 XCB、xkbcommon-x11、Cairo-XCB 与 GTK3 开发文件：

```bash
cmake -S . -B build-x11 -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX="$HOME/.local" -DSPINEL_IME_BUILD_TESTS=OFF \
  -DSPINEL_IME_BUILD_XIM=ON -DSPINEL_IME_BUILD_GTK3=ON \
  -DSPINEL_IME_GTK3_MODULE_DIR=lib/spinel-ime/gtk3
cmake --build build-x11 -j4
cmake --install build-x11
mkdir -p "${XDG_DATA_HOME:-$HOME/.local/share}/spinel-ime"
spinel_gtk_libdir="$(pkg-config --variable=libdir gtk+-3.0)"
spinel_gtk_abi="$(pkg-config --variable=gtk_binary_version gtk+-3.0)"
gtk-query-immodules-3.0 "$HOME/.local/lib/spinel-ime/gtk3/im-spinel.so" \
  "$spinel_gtk_libdir/gtk-3.0/$spinel_gtk_abi/immodules/im-xim.so" \
  > "${XDG_DATA_HOME:-$HOME/.local/share}/spinel-ime/gtk3-immodules.cache"
```

`gtk-query-immodules-3.0` 若不在 PATH，使用目标发行版提供的工具路径。上例使用独立缓存，保留系统的 XIM 传输模块，未修改系统 GTK 缓存。`SPINEL_IME_GTK3_MODULE_DIR` 必须是安装前缀内的相对目录；绝对路径与 `..` 会被拒绝，防止安装或打包越出前缀。应用通过 `GTK_IM_MODULE_FILE` 指向生成文件，并设置 `GTK_IM_MODULE=spinel XMODIFIERS=@im=spinel`。服务使用 `spinel-ime --xim`；词库及其他输入法退出方式仍遵循主说明。不要将宿主机库路径直接复制进不同容器中的应用，其模块和传输库必须能在应用自己的运行环境加载。

### Qt6

`SPINEL_IME_BUILD_QT6=ON` 构建可选的原生 Wayland 输入模块，需要 Qt6 GuiPrivate 开发文件。模块使用 QPA 私有接口，**必须按目标应用实际使用的 Qt 版本重新构建**，不可把本机 Qt 6.12.1 的模块复制给另一 Qt ABI 的应用。

默认安装到安装前缀的 `lib/qt6/plugins/platforminputcontexts`，实际相对库目录由 GNUInstallDirs 决定；`SPINEL_IME_QT6_PLUGIN_DIR` 可调整，但必须使用安装前缀内的相对目录。自定义前缀需让 Qt 的插件搜索路径包含对应 `qt6/plugins` 目录。应用通过 `QT_IM_MODULE=spinel` 选择模块，当前只支持 Wayland；Qt5、Qt XCB 尚未完成。

### XIM / XWayland

`SPINEL_IME_BUILD_XIM=ON` 构建实验性 XIM 前端，额外需要 XCB、xkbcommon-x11 和 Cairo-XCB。服务需显式添加 `--xim`，当前仍与 Wayland 后端一起运行，不是纯 X11 服务。

XIM 客户端通过 `XMODIFIERS=@im=spinel` 选择服务。协议本身缺少可靠的密码类型提示，因此此路径不进行个人学习；需要工具包适配或应用明确禁用组合，不能对所有旧应用承诺自动识别密码框。Xlib 测试探针已回归，真实应用兼容仍在推进。

### Electron / Chromium

`spinel-ime-ctl launch electron-wayland -- PROGRAM ...` 保留 Chromium 原生 Wayland / text-input-v3 参数，并清除继承的 `GDK_BACKEND`、`GTK_IM_MODULE` 及旧 GTK 模块缓存设置，让 GTK 子进程按自己的显示后端选择输入上下文。`gtk-wayland` 模式仍只用于明确为 GTK 原生 Wayland 的程序，不应套到整个 Electron 进程树。

已在隔离的本机 Electron 运行时中验证 Wayland 与 XWayland/GTK3 两条路径的 textarea、contenteditable 及受控编辑器。测试运行时与当前 Codex 的 Electron 可执行文件一致，但应用代码替换成自有测试编辑器，并使用宿主机图形库；**这些测试不代替真实应用界面验收**。2026-11-28，用户确认本机 Codex 原生 Wayland 日用输入正常，也确认飞书完全退出并改用同一路径后能够输入中文；具体入口及覆盖边界见 [本机日用验收](DAILY_USE.md)。

原生 Wayland 路径需要应用启用可用的文本输入支持，具体启动参数取决于其 Chromium/Electron 版本。XWayland 路径需要启用 XIM 的服务、可选 GTK3 模块与模块缓存，并对该应用设置：

```bash
GDK_BACKEND=x11 GTK_IM_MODULE=spinel XMODIFIERS=@im=spinel \
  GTK_IM_MODULE_FILE=/absolute/path/to/gtk3-immodules.cache \
  SPINEL_IME_GTK3_DIRECT_KEYS=1 /path/to/electron-app --ozone-platform=x11 --gtk-version=3
```

路径需替换成目标安装位置；应用已经运行时，二次启动可能只将请求转交旧进程，不会切换其已加载模块。此处不要求关闭应用安全沙箱。

`SPINEL_IME_GTK3_DIRECT_KEYS=1` 是显式的实验性 Electron 兼容模式：普通英文、修饰键和非组合态编辑键直接交给应用，避免 XIM 回送与 Chromium 已处理的事件交错。它通过独立服务的会话 D-Bus 状态与偏好接口处理语言模式及 Shift 切换，**要求保持控制接口启用，不能搭配 `--no-control`**。状态查询发生在焦点及模式切换时，不按每个英文字母查询；查询不会自动启动服务。不要对普通 GTK3 应用或整场会话全局设置这个变量，普通 GTK3 的标准传输也有独立回归。

两条 Electron 路径均覆盖完整 `shurufa`、连续 100/600 词、紧接退格、快速中英切换、Shift 切换与偏好、英文选区替换、十次焦点变化及密码直通。XIM 路径不学习文字；原生 Wayland 已增加服务崩溃、同窗口重连、停止后原文输入、已有选区保留与重启限额回归。XIM 单次重连有回归，但连续崩溃恰逢 GTK/Xlib 同步重连时仍出现过客户端阻塞；相关限额测试在关闭 XIM 编辑器后运行，不代表这个挂起问题已修复。跨应用模式一致性与真实 Codex 界面日用验收继续推进。

## 附加测试选项

```bash
cmake -S . -B build-tests \
  -DSPINEL_IME_TEST_GTK4=ON -DSPINEL_IME_TEST_GTK3=ON \
  -DSPINEL_IME_TEST_QT6=ON -DSPINEL_IME_BUILD_XIM=ON
```

附加测试要求相应 GTK/Qt 开发包；Xlib 探针还需要 X11 开发库及可用的 XWayland。Electron 回归通过 `SPINEL_IME_ELECTRON_PROBE` 接收 Wayland 测试启动器，`SPINEL_IME_ELECTRON_X11_PROBE` 接收 X11 启动器（同时启用 XIM 与 GTK3 测试），完整词库压力回归通过 `SPINEL_IME_TEST_DICTIONARY` 指定外部编译词库。所有输入注入测试运行在私有 headless labwc，会话 D-Bus、配置和运行目录独立于用户实际桌面。

## SpinelOS 集成边界

SpinelOS 将本目录作为 CMake 子项目构建，并链接小型控制客户端供顶栏与设置使用。子项目自身默认不安装；SpinelOS 桌面工程显式启用 Runtime 安装，由统一暂存脚本分发。独立构建默认启用安装。

SpinelOS 已将自研服务作为唯一默认后端，系统包、ISO 构筑、安装器、热部署、OTA 打包和设备更新共用 Runtime。独立软件的运行与安装不依赖这六条 SpinelOS 专用路径；代码已集成不表示云端 OTA 已发布。

## 0.2.0 的启停与启动器

服务可通过 `--supervise` 由同一程序的轻量父进程监护，不依赖 systemd 或外部守护程序。0.4.0 同时恢复就绪后的异常退出、明确的临时连接故障和就绪超时；0.4.1 首次就绪前最多六次尝试，单次就绪等待不超过五秒，总初始化期限十秒；成功就绪后使用独立的三十秒窗口，最多重启三次。配置错误、协议缺失和席位占用不重试。正常停止不会重启，监护进程收到退出信号后给 worker 1.5 秒清理时间，再终止未退出者。具体使用与已知限制见 [独立说明](../README.md) 和 [日用验收](DAILY_USE.md)。

`spinel-ime-ctl launch gtk-wayland|electron-wayland|electron-x11 -- PROGRAM [ARGS...]` 按参数数组启动程序，不执行 shell 拼接。Wayland 模式只影响所启动的进程，Electron 平台参数统一由启动器提供；不注入关闭沙箱或替换资料目录的参数。X11 模式要求服务启用 XIM，并提供目标应用环境中的 GTK3 缓存，可用 `--gtk-cache FILE` 显式选择。Qt 模块仍按上文要求单独配置，GTK/Electron 启动模式不代表对 Qt 的通用适配。

`spinel-ime-try` 是 POSIX shell 前台试用工具，使用 `id`、`dirname`、`mktemp`、`sleep` 等常规 Unix 工具（Arch 中由 bash/coreutils 提供）。只有显式使用 `--from-fcitx` 时才需要当前系统的 `pgrep`、`fcitx5-remote` 和 `fcitx5` 来切换及恢复原后端；这些程序不参与自研引擎的输入转换。已有服务、无效词库和不满足协议要求时，不会先退出原后端。被 SIGKILL、系统断电或原后端自身启动失败时无法保证自动恢复，用户可以按原桌面方式重新启用旧后端。


## 0.3.0 默认数据与简拼

构建默认在本地编译随源码固定的 `pinyin-simp` 词库，使用自研 `spinel-ime-query`，无需联网、Rime 编译器或第三方输入引擎。Apache-2.0 许可、AUTHORS、原始词库和来源记录均随独立安装与 CPack/Arch 包分发。可显式关闭 `SPINEL_IME_DEFAULT_DICTIONARY`，不影响自定义词库。

v2 编译文件增加独立的首字母 trie 根，复用已校验、可 mmap 的节点和词条区，不在每次输入时扫描词库或展开所有全拼／简拼组合。每个音节取一个字母，只对至少两个音节的词生成别名；每个简拼终端按词频和稳定顺序最多返回 128 个匹配，仍受解码 beam 64 和候选 32 上限限制。全拼与简拼的消费长度分开计算，保留分隔符和分段回退时的原始拼音。旧 v1 可继续查询全拼，通过 `--binary OLD --compile NEW` 离线重建为 v2 后才支持简拼。

`-`／`=` 仅在中文组合中作为前／后页，沿用 PageUp／PageDown 的页边界行为。英文、空组合和应用的 Ctrl／Alt／Super 快捷键不会改成翻页。

## SpinelOS 系统集成与独立安装的边界

SpinelOS 默认构建安装 Runtime 组件，由共用暂存脚本送入 ISO、OTA、热部署和本机升级。附加的系统迁移／会话脚本位于 SpinelOS 的 `archiso/airootfs/usr/local/bin/`，不是转换引擎依赖。它们使用宿主机的 bash、coreutils、util-linux（会话锁）、procps-ng（迁移旧进程）和 pacman（仅卸载旧包）。独立输入服务和 CPack 包不要求这些系统迁移脚本或 Arch 包管理器。

系统默认不启用 XIM，也不将 GTK3／Qt6 测试专用模块自动装入 Runtime。旧 Fcitx 环境、主题、下载及配置同步代码已从桌面移除；仍可选构建的自研实验适配不用于宣称其他桌面已兼容。

## 0.4.0 输入顺序、混拼与运行诊断

Wayland 合成器的 sync 回调不代表应用已经把文字写入缓冲区。对提供有效周边文本的客户端，服务从首笔提交起优先等待应用状态后再发送下一笔提交或原始编辑键，同时保留 500ms 看门狗以防拒收或无变化提交没有回报，避免繁忙应用中的跨通道重排。没有周边文本回报的终端仍保留原有有界等待路径，不把它描述为通用的应用确认协议。焦点、隐私目的或外部编辑改变时仍取消旧上下文。原始编辑的等待超时不再丢弃已知预测，迟到确认不会误取消新组合；长文本窗口补齐左侧时只比较足够长的末尾重叠，不使用短片段确认。预测状态只用于确认，不写入应用或学习数据。

简全混拼按词条的实际音节逐个匹配完整音节、单字母或 zh/ch/sh，不接受任意音节前缀。复用 v2 首字母索引，普通内存词库与压缩 mmap 词库使用同一匹配器，不扩展二进制格式、不下载数据、不复制整份映射词库。查询遍历上限为 4,096 状态、8,192 词条校验和 2,048 别名匹配，每个终端最多返回 128 项；全拼查询路径不受别名预算截断。混拼会增加歧义候选，保留原始拼写用于学习、分段选择和撤销。旧 v1 仍需重建 v2 才能使用简拼／混拼。

`--log-file FILE` 与 `--notify-failure` 均为可选监护参数，基础服务不依赖 Spinel Shell、GTK、libnotify、systemd 或外部日志程序。父进程以非阻塞管道收集 worker 输出，每次主循环最多排空 64 KiB，避免诊断洪流饿死就绪／退出回调；日志在写入时轮转，当前及两份历史各至多 1 MiB。迁移旧日志仅读取并保留末尾 1 MiB，拒绝符号链接和硬链接，设置 0600 权限。最终失败才尝试通过 `org.freedesktop.Notifications` 提醒一次，不自动启动通知服务；连接与投递共用一秒期限，不影响输入服务恢复过程。

0.4.1 将纯文本预测器抽到 `text_state.hpp`，不改变敏感字段清理与窗口匹配规则。前缀候选在消费相同字节数时优先完整拼音，再按频率排序；完整句子的候选分数与个人学习策略保持原有行为。日志轮转只有在替代文件可用后才关闭旧描述符；历史重命名失败时降级为当前文件内重建并写入标记，不使流永久失效，也不取消日志大小限制。

Wayland 前端内部按职责分为三个编译单元：`wayland_frontend.cpp` 管理协议对象、席位、候选窗、连接及控制生命周期；`wayland_keyboard.cpp` 处理键盘映射、事件批次、原始键转发、Shift 轻按与重复键；`wayland_text_sync.cpp` 处理文本状态、提交队列、应用确认及超时。共享状态声明位于私有 `wayland_internal.hpp`，使用内部命名空间，不属于安装接口。此次拆分保持原方法体与回调清理顺序，未修改协议、词库格式、运行依赖或应用接入要求；键盘转换规则仍复用独立的 `input_rules`。

## 0.4.2 日用输入与候选回归

剪贴板编辑仍由应用处理，服务不读取或代发剪贴板内容。Ctrl+V／Ctrl+Shift+V、Ctrl+X 与 Shift+Insert／Shift+Delete 被识别为不可按字形预测的编辑：键释放及修饰键正常转发，后续按下和中文提交等待应用状态变化，最多 500ms 后放行；无周边文本报告时也使用这一有界等待。普通原始编辑仍保持 100ms 路径，Ctrl+C 及终端粘贴快捷键含义不变。该边界防止异步粘贴被后续输入越过，但不能保证等待超过 500ms 的任意应用异步任务顺序；不重发已发送的文字。

提前解除剪贴板等待需具备可信的周边基线、非输入法来源的变化，且该报告不能匹配较早原始编辑的迟到预测。进入剪贴板编辑前也等待前一个原始编辑批次结束；前批次已超时而仍有未获确认的预测时，不将其旧基线用于提前确认。没有这些条件时使用 500ms 回退，不把旧的清空组合报告或迟到按键报告当作粘贴完成。可选 `SPINEL_IME_TRACE_FLOW=1` 只记录事件、长度、队列及来源标记，不记录输入或剪贴板文本。

协议上下文改变时，旧中文提交仍被取消；已经判定为直通的原始按键继续按 seat 转发，避免搜索框关闭后的 Ctrl+V 被上下文清理吞掉。未处理的输入和正常退出的清理策略不变。协议没有应用级剪贴板完成确认，周边状态仅作为有界的进度信号，不能据此承诺任意编辑器异步任务的完成时间。

保留既有的非补全候选优先规则，同类中默认全拼路径优先于简拼路径，再按原分数排序；明确的个人选词仍可覆盖全拼／简拼的默认偏好。`lue/lve` 与 `nue/nve` 仅在完整对应音节内互通，不将任意 u/v 互换，不跨越显式撇号或拼接 `lv + e` 等分离音节。普通 trie 和压缩 mmap 索引共用有界的补充匹配，限制为 4,096 状态、8,192 词条检查和 2,048 匹配；字面路径不受该预算截断。索引、二进制 v2、词库来源与个人日志格式不变，学习仍保留原始拼写。

`spinel_ime_daily_candidates` 对系统内置词库检查 42 条人工词句的实际候选排名，明确区分首选要求与歧义输入的第一页要求。`spinel_ime_daily_electron` 在私有 headless labwc 和私有剪贴板中验证普通、富文本及受控编辑区的延迟粘贴、剪切粘贴交接、表情选区／光标、拼音中间编辑、整句标点及 maxlength 拒收恢复；需显式提供 `SPINEL_IME_ELECTRON_PROBE`。它覆盖相关 Chromium/Electron 编辑场景，不能替代 Codex、飞书各版本应用本体的实测。
