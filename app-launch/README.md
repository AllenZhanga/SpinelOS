# Spinel App Launch

独立的应用启动适配层。运行环境是 **Linux、procfs、Python 3.10 或以上**；运行时只使用 Python 标准库，不依赖 Spinel Shell、GTK、输入法或 labwc。没有常驻服务。

```bash
cmake -S app-launch -B build/app-launch
ctest --test-dir build/app-launch --output-on-failure
cmake --install build/app-launch --prefix "$HOME/.local" --component Runtime
```

`bin/spinel-app-launch` 与 `share/spinel-app-launch/adapters/*.json` 构成独立安装包，目录整体可按 prefix 安装或移除。

```bash
spinel-app-launch --auto -- /path/to/application --some-argument
spinel-app-launch --adapter feishu -- distrobox-enter -n my-container -- /usr/bin/bytedance-feishu-stable
```

也可由应用自身的 `.desktop` 文件在 `Exec=` 中显式使用这些命令，保留原始命令的参数与 `%U` 等字段；无需修改应用本身。不自动扫描或改写用户桌面入口。

Spinel Shell 如果在 PATH 中找到这个可执行文件，就将普通桌面应用的启动命令交给它；否则仍按原方式直接启动。Shell 不读适配配置、不知道具体应用或应用的私有退出码。通用进程监控只识别标准成功、失败和信号。

适配配置放在本项目的 `adapters/`，不编译进桌面核心。新增适配只需部署独立配置并验证行为，不需重编译 Shell。自动模式遇到无效配置会告警并跳过，避免一个坏配置影响所有应用。

配置字段如下；程序名匹配及参数判断都在独立启动器内完成。

| 字段 | 含义 |
| --- | --- |
| `schema` | 当前为 `1` |
| `executables` | 允许的程序 basename，不含路径 |
| `arguments` | 允许的启动参数；有其他参数时不转换退出码 |
| `profile` | `$XDG_CONFIG_HOME`（默认 `~/.config`）下的单层目录名 |
| `instance_executable` | 现存实例的可执行文件 basename |
| `handoff_exit_codes` | 已验证的交接返回码，范围为 1–125；仍须满足实例证据 |
| `environment_unset` | 可选，应用启动前清除的环境变量名；在容器及原有 `env` 包装之后执行，不影响其他应用 |

没有现存实例证据时，启动器用 `exec` 替换自身，不留下 Python 监控进程。匹配配置可以通过 `environment_unset` 清除应用的遗留环境覆盖，冷启动和 URI 打开同样生效；其余参数、工作目录、输出与退出状态保持直通。没有匹配配置时环境也保持直通。有证据且参数符合规则的匹配启动才短暂等待子进程，返回指定退出码且实例未改变时转为标准成功；其余退出／崩溃仍原样传递，终止信号转发给对应启动进程。

现有实例必须属于同账户、同主机，默认 profile 的锁、cookie、可执行程序和 PID 启动时间前后一致。冷启动、失效锁、实例被替换、未知参数、HOME／profile 覆盖不能触发成功转换。

目前提供的飞书适配处理已复现的默认单实例交接：发送 START 并收到 ACK 后以 `0x20000022` 退出，POSIX 暴露为 34；具体程序名、profile 路径和返回码只存在于 `adapters/feishu.json`。退出码转换不覆盖文件／URI 打开或额外参数。该配置还清除 GTK 专用输入环境，避免会议子进程误加载 Wayland 输入模块；保留原命令中的 Chromium Wayland / text-input-v3 参数，聊天中文输入仍由自研服务完成。没有引入飞书源码，也不修改飞书数据或安装其他输入法。

Ubuntu 24.04 兼容容器的屏幕共享还需要 `libpipewire-0.3-0t64`、`libspa-0.2-modules` 与 `pipewire-bin` 提供的客户端配置。新装 `.deb` 时 `spinel-pkg` 自动检查；已有容器可在宿主执行 `spinel-pkg repair ubuntu`，不重装应用、不创建新容器、不启动容器音视频服务。完整客户端存在时不会联网；安装失败会明确返回失败。原生应用或其他容器发行版不能套用 Ubuntu 包名。

与 SpinelOS 一同分发时，独立组件通过共享暂存入口安装：ISO、本机升级、开发部署和离线安装得到相同文件。Python 运行时已由系统现有 UMU 依赖提供；本组件的独立安装仍需调用方自行保证上述运行环境。本轮不发布 OTA。
