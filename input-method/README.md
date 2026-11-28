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
- `spinel-ime-ctl`：查询状态、切换中英文及修改候选偏好。

## 准备词库

基础软件包不附带未经确认授权的第三方词库。请自行取得有权使用的 UTF-8 词库；支持 `词条<TAB>空格分隔的拼音<TAB>整数词频` 的 TSV，以及符合这一列顺序的 Rime 文本词库。仅导入数据，不运行第三方输入引擎。

```bash
mkdir -p "${XDG_DATA_HOME:-$HOME/.local/share}/spinel-ime"
"$HOME/.local/bin/spinel-ime-query" --dictionary /path/to/words.tsv \
  --compile "${XDG_DATA_HOME:-$HOME/.local/share}/spinel-ime/system.spindict"
```

请将 `/path/to/words.tsv` 替换为实际文件。重新分发词库前需随数据保留来源、版本、授权与要求的署名。测试目录内的人工小词库只用于回归，不代表日用词汇覆盖。

服务优先寻找 `$XDG_DATA_HOME/spinel-ime/system.spindict`，默认 `~/.local/share/spinel-ime/system.spindict`；然后寻找程序安装前缀下的 `share/spinel-ime/system.spindict`，最后查找构建时配置的数据目录。也可以显式传入 `--dictionary FILE.spindict`。

## 启动、控制与退出

在满足协议要求的 Wayland 桌面中，以普通用户启动：

```bash
"$HOME/.local/bin/spinel-ime"
```

每个 seat 同时只能由一个输入法注册占用。试用前需通过现有桌面的输入法管理方式退出原后端；本程序不会自动结束其他输入法、修改桌面身份或重写全局环境。已经启动的应用可能需要重新打开并使用其原生 Wayland 输入路径。以 `Ctrl+C` 结束前台服务，再按原方式启动此前的输入法。

默认中文全拼，空格确认，数字选词，方向键编辑，Page Up/Down 翻页，Enter 提交原始输入，Esc 取消，Ctrl+空格切换中英文。默认也支持轻按 Shift 切换。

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
  --archive build/spinel-ime-0.1.0-Source.tar.gz --labwc /usr/bin/labwc
```

该检查在临时目录解包、构建及安装到含空格的前缀，检查基础服务未链接 GTK/Qt/WebKit/VTE，并在私有 headless 合成器中启动已安装服务；不访问真实桌面的输入会话。

Arch 构建机上可将上述本地源码包制作为原生开发预览包：

```bash
python3 packaging/package_arch.py \
  --archive build/spinel-ime-0.1.0-Source.tar.gz --output build/packages
```

此命令需要 `makepkg` 及配方列出的构建依赖，只生成包，不安装依赖、不安装软件，也不修改系统输入法。生成的 PKGBUILD 固定本次源码包的 SHA-256。包不附带第三方词库或可选 GTK/Qt 模块，仍需按本说明准备数据和应用接入。发行版的包管理器只负责文件安装，桌面协议要求保持不变。

使用原构建目录卸载：

```bash
cmake --build build --target uninstall
```

卸载按该构建目录的安装清单删除文件，保留个人词库和偏好。系统前缀安装、卸载需要相应权限；通过发行版包管理器安装的版本，应使用同一包管理器卸载。
