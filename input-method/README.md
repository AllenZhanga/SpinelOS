# Spinel Input Method

独立的 Linux 原生中文输入法，当前为开发预览版。自行实现拼音转换、候选排序、组合编辑、个人学习、输入服务和候选窗；可导入外部词库数据。无需安装 SpinelOS、Spinel 桌面、Fcitx 或 Rime。

当前优先验证 SpinelOS 的 labwc 会话。其他系统可独立构建，但桌面协议与应用兼容必须另行验证。**安装成功不等于当前桌面能够接入输入法。** 具体要求、已验证环境、可选适配和限制见 [运行环境](docs/RUNTIME.md)。

## 独立构建与安装

只需要本目录；可以将 `input-method/` 单独复制到其他位置构建。Linux、C++20 编译器、CMake 3.20+、pkg-config、Wayland 开发库及协议 XML、xkbcommon、GLib/GIO、Cairo/Pango 和 Fontconfig 是基础构建依赖。基础服务不要求 GTK、Qt、WebKit、VTE、OpenSSL 或 Spinel 桌面开发包。

在本目录执行，无需 root：

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX="$HOME/.local" -DSPINEL_IME_BUILD_TESTS=OFF
cmake --build build -j4
cmake --install build
"$HOME/.local/bin/spinel-ime" --version
"$HOME/.local/bin/spinel-ime" --check-environment
```

环境检查只读取 Wayland registry，不注册输入法、不抓取键盘，也不停止当前输入法。返回 0 表示所需接口可见；它不证明接口授权、输入法占用状态或应用适配已经通过。

基础安装提供：

- `spinel-ime`：输入服务与原生候选窗。
- `spinel-ime-query`：导入、编译、校验及查询词库。
- `spinel-ime-ctl`：查询状态、切换中英文、修改偏好、停止服务及按应用选择输入接入。
- `spinel-ime-try`：前台试用与退出恢复工具，使用 POSIX shell；旧后端的切换为显式可选项。

## 准备词库

默认软件包附带 65,125 条 `pinyin-simp` 词条（Apache-2.0），构建时由自研编译器预编译，安装后无需联网下载或手动导入。保留了上游原始数据、LICENSE、AUTHORS 与 [固定版本及 SHA-256](data/pinyin-simp/PROVENANCE.md)，安装在 `share/spinel-ime/sources/pinyin-simp/`。仅使用词库数据，不运行 Rime 或 Android 的输入程序。词汇覆盖属于基础规模，后续继续改进排序和覆盖。

`SPINEL_IME_DEFAULT_DICTIONARY=OFF` 可构建不含词库的软件包。也可以替换成自己有权使用的 UTF-8 数据；支持 `词条<TAB>空格分隔的拼音<TAB>整数词频` 的 TSV，以及符合这一列顺序的 Rime 文本词库。仅导入数据，不运行第三方输入引擎。

```bash
mkdir -p "${XDG_DATA_HOME:-$HOME/.local/share}/spinel-ime"
"$HOME/.local/bin/spinel-ime-query" --dictionary /path/to/words.tsv \
  --compile "${XDG_DATA_HOME:-$HOME/.local/share}/spinel-ime/system.spindict"
```

请将 `/path/to/words.tsv` 替换为实际文件。重新分发词库前需随数据保留来源、版本、授权与要求的署名。测试目录内的人工小词库只用于回归，不代表日用词汇覆盖。

0.3.0 编译词库格式为 v2，含独立的 mmap 简拼索引；查询不逐次遍历全词库。旧 v1 文件仍可读取全拼，但需要重新编译后才能使用简拼，不必重新取得原始 TSV：

```bash
spinel-ime-query --binary /path/to/old.spindict --compile /path/to/new.spindict
```

确认新词库查询正常后再替换自定义词库；操作不合并或修改个人学习日志。

服务优先寻找 `$XDG_DATA_HOME/spinel-ime/system.spindict`，默认 `~/.local/share/spinel-ime/system.spindict`；然后寻找程序安装前缀下的 `share/spinel-ime/system.spindict`，最后查找构建时配置的数据目录。也可以显式传入 `--dictionary FILE.spindict`。

## 启动、控制与退出

在满足协议要求的 Wayland 桌面中，以普通用户启动：

```bash
"$HOME/.local/bin/spinel-ime"
```

每个 seat 同时只能由一个输入法注册占用。试用前需通过现有桌面的输入法管理方式退出原后端；本程序不会自动结束其他输入法、修改桌面身份或重写全局环境。已经启动的应用可能需要重新打开并使用其原生 Wayland 输入路径。以 `Ctrl+C` 结束前台服务，再按原方式启动此前的输入法。

默认中文全拼，支持多音节词的首字母简拼，例如 `nh` → 你好、`srf` → 输入法、`zg` 可选中国。歧义按词频和个人学习排序，`zg`／`zhg` 也可能优先显示“这个”。0.4.0 支持逐音节混合全拼、单字母简拼和 `zh/ch/sh` 声母，例如 `shurf`、`shurfa` → 输入法，`zhg` 可选中国，`zhongg` → 中国；也可用撇号明确音节边界，如 `shu'r'f`。不将任意音节前缀当作简拼。空格确认，数字选词，方向键编辑，Page Up/Down 或 `-`/`=` 翻页，Enter 提交原始输入，Esc 取消，Ctrl+空格切换中英文。默认也支持轻按 Shift 切换。没有组合或处于英文模式时，`-` 和 `=` 正常输入符号；Ctrl/Alt/Super 组合键仍交给应用。

服务运行后，另一终端可以执行：

```bash
"$HOME/.local/bin/spinel-ime-ctl" status
"$HOME/.local/bin/spinel-ime-ctl" english
"$HOME/.local/bin/spinel-ime-ctl" set page-size 5
"$HOME/.local/bin/spinel-ime-ctl" set shift-switch off
"$HOME/.local/bin/spinel-ime-ctl" set theme dark
```

控制工具通过用户会话 D-Bus 通信，不依赖 Spinel 设置面板，也不会因查询状态而自动启动输入后端。使用 `spinel-ime --no-control` 可在没有会话 D-Bus 的环境中运行输入链路，但此时不能使用控制工具。

偏好保存到 `$XDG_CONFIG_HOME/spinel-ime/config.conf`，个人学习保存到 `$XDG_DATA_HOME/spinel-ime/personal.log`；默认分别使用 `~/.config` 和 `~/.local/share`。`--config`、`--user-dictionary` 可指定其他位置；`--no-learning` 禁用学习。

安装不会自动切换现有输入法，也不会建立自启。完成本机验收后，可将服务加入当前桌面自己的用户启动机制；服务需要在 Wayland 会话可用后启动，不要求 systemd。

## 本机日用试用与恢复

0.5.0 优先完善 labwc 上的原生 Wayland 日用路径。词库准备完成后，以桌面普通用户在终端运行：

```bash
"$HOME/.local/bin/spinel-ime-try" --from-fcitx
```

仅当当前后端是 Fcitx5 时使用 `--from-fcitx`。它在校验协议、词库和已有服务后，明确退出当前用户的旧后端，启动受监护的自研服务；正常退出、Ctrl+C 或启动失败时尝试恢复原 Fcitx5。未使用这个选项时不切换旧后端，输入法本身不要求安装 Fcitx。其他旧后端由用户按桌面方式退出和恢复。

试用保持前台运行。另一终端启动 GTK 或 Electron 应用：

```bash
"$HOME/.local/bin/spinel-ime-ctl" launch gtk-wayland -- /path/to/gtk-app
"$HOME/.local/bin/spinel-ime-ctl" launch electron-wayland -- /path/to/Codex
```

路径需替换为实际程序。启动器只为新应用设置输入环境和平台参数，不修改会话全局配置，不关闭应用沙箱，也不更换账户资料目录。已经运行的单实例应用必须先由用户正常退出，再从启动器打开。

Codex 位于 Distrobox 等应用环境时，在该环境中运行安装的控制工具与应用；控制工具必须兼容目标环境的运行库，并连接同一用户会话 D-Bus。当前本机的具体试用步骤见 [本机日用验收](docs/DAILY_USE.md)。

直接启动服务也可使用：

```bash
"$HOME/.local/bin/spinel-ime" --supervise
"$HOME/.local/bin/spinel-ime-ctl" stop
```

`--supervise` 恢复成功就绪后的异常退出，也重试返回临时故障状态 75 的连接初始化失败和 5 秒就绪超时：首次就绪前最多 6 次尝试，间隔为 200/400/800/1600/3200ms，全部初始化共用 10 秒期限，单次就绪等待不超过 5 秒；成功就绪后的崩溃独立使用 30 秒内最多 3 次重启和 200/400/800ms 退避。无效配置、缺少协议、席位占用、正常停止或超出预算会退出。首次就绪前的重试不清理应用已有组合；只有成功运行后的重启才使用组合恢复逻辑。新 worker 重新加载已保存偏好与个人词库，语言回到启动值，不恢复或学习崩溃时未确认的组合。父监护进程退出时会请求其 worker 退出；不能把它描述为所有硬件/内核故障下的输入恢复保证。`--no-control` 下使用前台 Ctrl+C 或终止监护进程。

`--log-file FILE` 和 `--notify-failure` 是 `--supervise` 的可选参数。日志由父进程汇总并在写入时轮转，不轮询、不调用外部守护程序；当前与两份历史各最多 1 MiB，迁移旧大文件保留末尾。通知使用标准 freedesktop 接口，最终失败时提醒一次，正常停止不提醒；没有通知服务也可以独立运行。默认不创建日志文件或发送通知。

当前 XIM 单次崩溃重连有回归，但连续崩溃发生在 GTK/Xlib 同步握手期间仍可挂住客户端。因此本机 Codex 日用试用优先使用上述原生 Wayland 启动器，X11 兼容模式继续作为实验选项，不按原生 Wayland 的恢复范围承诺。

## 云端语音输入（第一版）

默认按键为右 Ctrl，语音开关默认关闭。在 SpinelOS 的「系统设置 → 外观 → 输入法 → 云端语音输入」选择服务、保存独立的语音 API Key，再启用。单独按住 350ms 后开始录音，松开后上传识别并将文字提交到原输入框；录音和识别状态显示在原生候选窗中，中英文模式均可使用。左 Ctrl、F8/F9/F10/F12 可选。Fn 是否上报取决于硬件，第一版没有通用 Fn 绑定。

Ctrl 按下、释放及修饰键不延迟、不吞键；与其他键组合时取消语音，原 Ctrl+A/C/V 等继续由应用处理。功能键为了区分短按和长按，会暂存到松开／组成组合键时再转发；单独长按则作为语音操作消费。Esc、其他按键、输入框切换或外部编辑会取消录音／待返回结果；密码、PIN 与敏感字段不录音。初版仅接入原生 Wayland 文本输入链路，不承诺 XIM 应用可用。已有拼音组合时先完成该组合，再使用语音。

默认使用 [DeepSeek ASR](https://api-docs.deepseek.com/zh-cn/guides/asr/) 的 `https://api.deepseek.com/v1/tools/asr`：整段 WAV 上传，自动识别语言，不传聊天模型。也可选择 OpenAI 兼容服务，填写完整的 HTTPS 转录地址及其支持的语音模型（默认 `gpt-transcribe`）。两种服务都要求返回 JSON `text`。不自动重试上传，防止重复计费。

独立安装可使用控制工具：

```bash
spinel-ime-ctl set voice-key Control_R
spinel-ime-ctl set voice-provider deepseek
spinel-ime-ctl set voice-endpoint https://api.deepseek.com/v1/tools/asr
spinel-ime-ctl voice-key  # 从标准输入读取一行 Key；推荐使用设置页，避免终端回显
spinel-ime-ctl set voice-enabled on
```

语音偏好与普通输入偏好同存 `config.conf`；凭证独立存为同目录的 `config.conf.voice-secret`，权限 0600，**为本机权限隔离的明文文件，并非加密密钥环**。设置／状态／日志不返回 Key，不自动复用其他 AI 功能的凭证或环境 Key。更换接口后须重新保存凭证；输入空行或点击「清除」撤销保存的 Key。普通设置文件不含 Key。不要将凭证加入版本管理或诊断包。

按需启动的 `spinel-ime-speech` 仅需 Python 3 标准库及 PipeWire 的 `pw-record`，不链接或启动 WebKit。PCM 与上传 WAV 仅在内存中处理，不生成本地录音文件；上传后云端如何保留音频由服务商政策决定。采集为 16kHz、16bit、单声道，单次最多 115 秒；低电平／过短片段跳过上传，网络请求有超时，并继承会话的 HTTP(S) 代理环境。识别文字上限 4000 UTF-8 字节。设置仅接受 HTTPS，凭证绑定完整接口地址，不跟随重定向。

`spinel_ime_voice` 在私有 headless labwc 中使用模拟 worker 验证按键与文本提交；`spinel_ime_voice_worker` 离线检查录音管道、WAV、上传格式、凭证和响应校验，不使用真实麦克风或云端 Key。这些测试不替代真机音频及服务商账号验收。

## 测试、打包与卸载

```bash
cmake -S . -B build-tests -DCMAKE_BUILD_TYPE=Release
cmake --build build-tests -j4
ctest --test-dir build-tests --output-on-failure
```

基础测试包含转换核心、渲染、协议编解码及可用时的隔离 labwc 链路。GTK4、GTK3、Qt6 和 Electron 应用回归为显式启用的附加测试，详见运行环境文档。

独立构建目录支持 CPack：

```bash
cmake --build build --target package
cmake --build build --target package_source
```

源码包只包含本项目，不需要 SpinelOS 仓库其他目录。二进制包仍受 CPU 架构、glibc、libstdc++ 和图形库 ABI 约束，不能把在新版本 Arch 上生成的包宣称为所有发行版通用。其他系统优先从源码构建。

二进制 tar 包适合解压到一个独立目录试用，程序位于包内的 `bin/`。不要将其文件手工混拷进系统目录；退出服务后删除整个解压目录即可移除该试用副本，用户数据目录保持不变。

验证源码包是否脱离本仓库也能构建、安装及启动：

```bash
python3 tests/check_source_package.py \
  --archive build/spinel-ime-0.5.0-Source.tar.gz --labwc /usr/bin/labwc
```

该检查在临时目录解包、构建及安装到含空格的前缀，检查基础服务未链接 GTK/Qt/WebKit/VTE，并在私有 headless 合成器中启动已安装服务；不访问真实桌面的输入会话。

Arch 构建机上可将上述本地源码包制作为原生开发预览包：

```bash
python3 packaging/package_arch.py \
  --archive build/spinel-ime-0.5.0-Source.tar.gz --output build/packages
```

此命令需要 `makepkg` 及配方列出的构建依赖，只生成包，不安装依赖、不安装软件，也不修改系统输入法。生成的 PKGBUILD 固定本次源码包的 SHA-256。包默认包含上述授权词库及来源文件，不附带可选 GTK/Qt 模块，仍需按本说明配置应用接入。发行版的包管理器只负责文件安装，桌面协议要求保持不变。

使用原构建目录卸载：

```bash
cmake --build build --target uninstall
```

卸载按该构建目录的安装清单删除文件，保留个人词库和偏好。系统前缀安装、卸载需要相应权限；通过发行版包管理器安装的版本，应使用同一包管理器卸载。

## SpinelOS 系统默认集成

SpinelOS 已切换为唯一自研后端：系统会话通过 `spinel-ime-session` 启动受监护服务，使用系统分发的授权默认词库；升级会卸载旧 Fcitx 后端，并删除旧桌面双轨配置与 yaml-cpp 构建依赖。独立软件安装仍不修改其他桌面的全局配置。系统升级、日用检查与问题反馈参见 [SpinelOS 日用说明](docs/DAILY_USE.md)。

0.4.1 为应用提交确认保留 500ms 看门狗（无周边状态时仍为 100ms），防止输入框拒收文字或不回报状态时永久阻塞后续输入。超时仅放行待处理队列，不重发可能已经处理的文字，也不证明提交已被应用接受。正常报告仍立即解除等待。

0.4.2 为异步剪贴板编辑增加独立的有界顺序保护，保持应用自己的 Ctrl+V 行为；兼容 `lue/lve`、`nue/nve`，完整拼音默认优先于简拼，个人选词仍可调整偏好。新增实际终端 PTY、Electron 日用编辑与默认词库排名回归，范围和限制见 [运行环境](docs/RUNTIME.md#042-日用输入与候选回归)。

0.5.0 支持中文模式中的离线英文候选、词库规范大小写与保守补全，保持中文排序和原样 Enter；词库与限制见 [中英文混输](docs/MIXED_INPUT.md)。
