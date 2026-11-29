# Windows 应用兼容环境

## 准备任务与窗口

点击准备后，后台任务持续读取进度；关闭窗口后仍继续，独立准备窗口的最后一窗关闭也不会提前结束任务。重新打开可查询最终就绪状态；失败详情记录到 `~/.local/state/spinelos/apps.log`。准备任务最多运行 30 分钟，超时后报告失败；这不提供断电或强制结束应用后的续传。

切换失败会保留原配置，但使就绪标记失效，需重新准备所选引擎或原引擎后再运行，避免启动迁移未完成的环境。界面与受管理的任务分离，具体边界和验收见 [架构审计](ARCHITECTURE_AUDIT.md)。

SpinelOS 默认使用 **UMU-Proton + UMU Launcher + 配套 Linux Runtime**。打开下载的 EXE、游戏、普通软件或安装包均使用同一默认入口，不要求安装 Steam，不读取 Steam 的默认 Proton，不注册兼容工具，也不改写 Steam 游戏配置。

系统应用商店不再提供独立 Wine 备用项，也不为其下载单独的 DXVK/vkd3d 副本。Proton 自带的 Wine 和 Mono/Gecko 等内部组件属于兼容引擎，不能作为清理独立 Wine 的目标。「Windows 应用」隐藏这些内部依赖，正确解码注册表中的 UTF-16 转义名称；同一游戏已登记专用环境时不再重复显示旧共享环境的安装记录。

## 使用方式

- 双击 EXE、BAT/CMD 批处理、MSI 安装包或 LNK 快捷方式，或在文件管理器中选择「运行 Windows 程序」。环境尚未准备时显示原生「Windows 兼容设置」窗口。
- 批处理、安装包和快捷方式通过所选 Proton 内部的 Windows 文件关联启动，保持目标目录为工作目录；批处理启动的子程序继承同一应用环境，不调用宿主系统 Wine 或创建 `~/.wine`。文件类型定义和默认入口随 ISO、OTA、本机升级及热部署同步，保留用户自行选择的默认应用。
- 系统默认选中 UMU-Proton。点击「准备并运行」后安装缺少的运行器和 Runtime、创建应用环境，再启动程序。准备过程提供进度日志，失败后可以重试。
- 在 EXE 的右键菜单选择「兼容设置…」，或在「Windows 应用」对应行点击设置图标，可为该应用改用 GE-Proton、DW-Proton 或 WE-Proton。
- 可选引擎只在用户准备该引擎时安装，不会同时下载全部引擎。安装完成后，其他选择同一版本的应用共享运行器文件。
- 安装器写入自己环境内的程序和 `.lnk` 快捷方式继承安装器配置。无需逐个识别子 EXE 是游戏还是普通软件。

普通 Windows 软件是否可用仍取决于其 API、组件与驱动需求；运行器入口测试通过不代表所有软件兼容。没有明确游戏标识时使用 UMU 的通用配置，不通过文件名猜测并套用某款游戏的修复。

## 数据、切换与更新

使用 XDG 用户目录，不硬编码用户名：

- `~/.config/spinelos/windows-apps/<id>.json`：应用选择及固定的引擎版本。
- `~/.local/share/spinelos/windows/runners/<engine>/<version>/`：同一用户各应用共享的运行器。
- `~/.local/share/spinelos/windows/apps/<id>/`：独立应用环境，包含注册表、虚拟 C 盘和应用设置。
- 配套 Runtime 由 UMU 管理；不把 Steam 客户端作为依赖。

应用标识由规范化的程序路径生成。首次准备从指定上游正式发布安装，记录版本；以后启动使用这个固定路径，不追随上游 latest 自动换引擎。UMU Runtime 自动更新在启动路径中关闭，首次缺失组件仍由 UMU 准备。后续系统版本若提供升级功能，必须显式验收并迁移，不能隐式改动已固定的应用版本。

运行中的应用持有环境共享锁，切换/准备需要独占锁；另检查同环境的 Wine server，拒绝和其他版本同时修改一个环境。首次迁移已有注册表前，原子备份 `user.reg`、`userdef.reg`、`system.reg` 到环境内的 `.spinel-before-umu`，后续不覆盖。该备份是注册表备份，不是完整应用环境快照。

准备失败不会保存新的引擎选择；环境就绪标记会失效，要求重试准备，避免把部分迁移的环境误当作可直接启动。关闭设置窗口不等于确认切换成功，以最终准备结果为准。

## Steam 全局规则与窗口标识

Steam 的全局 `CompatToolMapping/0` 使用优先级 `75`，不能设为强制覆盖原生 Linux 工具的 `250`。桌面启动及打开 Steam 前会在 Steam 未运行时迁移过高的全局优先级，保留所选引擎和各游戏的独立规则；首次修改前备份为 `config.vdf.before-spinel-global-compat`。已有配置缺少全局默认项时保持原状；格式损坏、键重复或外部管理的符号链接不自动改写。Steam 正在运行时延后到下次桌面启动或打开 Steam，避免其配置被覆盖。

此迁移随现有桌面二进制分发，ISO、安装、热部署、OTA 和本机升级共用，不修改系统 Windows 应用的配置、固定引擎版本或 prefix。系统 Windows 入口继续由 `spinel-windows` 和 UMU 管理。

Proton／UMU 的 `steam_app_default`、`steam_app_0` 是通用窗口标识，不代表 Steam 客户端。Dock 和窗口匹配优先按应用名称解析实际快捷方式，不能因这些标识包含 `steam` 而使用 Steam 图标、归入 Steam 固定项或退出 Steam；数字游戏标识仍可用于对应游戏的窗口匹配。

## 原有 Windows 应用

原有 `~/.local/share/spinelos/wine-prefix`、游戏文件及存档保留原位，不复制大型游戏、不自动删除 Wine 软件包。原环境中的应用仍使用该环境；首次切换到 UMU 前需要正常关闭其中的 Windows 程序。

旧环境内的多个应用原本共用一个 C 盘，因此只能在关闭其他程序后切换该环境使用的引擎。需要并行使用不同引擎时，应通过各应用独立环境重新安装；不会通过复制整个旧 C 盘或合并 Steam compatdata 来伪造隔离。

「Windows 应用」直接读取 Wine 的 UTF-8 注册表文件列出安装记录，刷新列表不会启动运行器或触发下载。现有程序快捷方式通过系统入口启动时沿用相应环境。

环境状态查询、列表与快捷方式扫描、启动前查询和卸载前查询在后台执行，不阻塞 GTK 主循环。状态 helper 默认 5 秒超时，可取消；关闭查询窗口会停止对应查询子进程。失败后设置窗口提供「重试读取」，不会把查询失败当成首次安装或悄悄选择默认引擎。准备／下载与已启动的 Windows 程序不套用这个查询超时。

全局枚举跳过并告警无关的损坏配置，命令行写入 stderr，图形查询将告警记录到应用日志；标准输出仍是可解析的状态数据。涉及当前目标或所属环境的损坏／缺失配置则明确报错，保留原环境，不另建替代 C 盘。单个环境的就绪标记损坏也不会阻断其他环境的列表和代理刷新。

## 组件来源与安装完整性

- UMU-Proton：`Open-Wine-Components/umu-proton`
- GE-Proton：`GloriousEggroll/proton-ge-custom`
- DW-Proton：`dawn-winery/dwproton-mirror`
- WE-Proton：`SHORiN-KiWATA/we-proton`，继续通过 UMU 启动，运行器存放在 `runners/we/<version>/`。切换复用所属应用的 C 盘，不自动改变其他环境或 Steam 的选择。

`spinel-windows` 仅访问白名单上游的正式 Release，选择 x86_64 包，通过 HTTPS 下载，并按发布资产 SHA-256 或匹配文件名的 SHA-256/SHA-512 校验文件验证。下载中断、长度不符或校验失败时不会发布安装记录。解包限制路径、特殊文件和逃逸链接，在临时目录完成后原子发布；并发请求共享安装锁。

下载筛选排除源码包（文件名中的独立 `source`／`sources`／`src` 段），避免将 WE-Proton 同时发布的运行包和源码包判为多个构建。同一构建同时提供 `.tar.gz`／`.tar.xz` 时，先按校验信息选择，同等条件优先 `.tar.xz`；多个不同运行构建仍拒绝歧义，不任取第一个。额度耗尽、上游服务异常和连接失败分别显示可操作的提示，避免把所有失败都显示成 Python 网络异常。

代理和中文字体继续由 `spinel-wine` 在对应环境统一设置；后台代理刷新仅处理已就绪的环境，不触发组件安装。图形 DLL 由 Proton 管理，避免叠加备用 Wine 的 DXVK/vkd3d。

## 构建、安装与分发

ISO 包清单包含 `umu-launcher`；它提供 Python 及启动依赖。原生 CMake 安装仅安装 SpinelOS 自有组件；已有系统缺少 UMU 时，准备窗口通过系统包管理器申请安装 `umu-launcher`，不安装 Steam。CMake、ISO、安装器、开发部署和更新载荷均包含 `spinel-windows`、`spinel-proton` 和 `spinel-wine`。

```bash
cmake -S desktop -B build/linux-amd64 -DCMAKE_BUILD_TYPE=Release
cmake --build build/linux-amd64 -j4
ctest --test-dir build/linux-amd64 --output-on-failure
sudo cmake --install build/linux-amd64
```

命令行诊断（目标路径必须使用参数，不拼接 shell）：

```bash
spinel-windows status --target /path/to/program.exe
spinel-windows prepare --target /path/to/program.exe --engine umu
spinel-windows run --target /path/to/program.exe -- /path/to/program.exe
spinel-files --windows-runtime /path/to/program.exe
```

CTest 覆盖无 Steam 的默认选择、四个引擎的安装与校验、源码包筛选、失败重试、并发安装、应用独立环境、安装后程序继承、版本固定、旧数据保留和 Steam 配置不变；核心测试继续覆盖真实 C++ 启动入口的参数转发、代理和字体同步。
