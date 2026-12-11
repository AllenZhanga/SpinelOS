# 飞书会议与屏幕共享回归

## 故障与边界

2026-12-11 在 SpinelOS / labwc 与 Ubuntu 24.04 Distrobox、飞书 7.72.23 的组合中，已有崩溃转储显示两条独立链路：

1. 会议 `iron` 子进程在 `im-wayland.so:im_module_init` 中向 `wl_proxy_get_version` 传入空指针。旧应用入口强制的 `GTK_IM_MODULE=wayland` 与 `GDK_BACKEND=wayland` 被子进程继承。
2. 屏幕共享在 `PipeWireCapture::playPipeWireStream` 调用 `pw_context_connect_fd` 时使用空 context。容器内只有库、缺少 `/usr/share/pipewire/client.conf`；本地最小探针复现 `pw_context_new` 失败，应用 stderr 也有相同的缺配置错误。

宿主 Portal、PipeWire 和 WirePlumber 当时仍在运行。飞书也应检查初始化失败，但系统集成需首先提供正确环境。不能把修复后的模块测试等同于真实会议或屏幕共享已经通过。

## 修复边界

- `app-launch/adapters/feishu.json` 声明需要清除的 GTK 环境；通用适配器在真正的应用命令前插入 `env -u`，位置在 Distrobox 与原有 `env` 包装之后。冷启动、URI 打开也适用；私有退出码转换仍受原来的参数与实例证据约束。
- 通用 `electron-wayland` 输入启动模式同样清除 GTK 覆盖，继续传递 `--ozone-platform=wayland --enable-wayland-ime --wayland-text-input-version=3`。GTK 原生模式保持原行为，不更换自研输入后端。
- `spinel-pkg` 安装 Ubuntu `.deb` 前保证 PipeWire 客户端库、SPA 模块和配置齐全；已有容器通过 `spinel-pkg repair ubuntu` 修复。检查以实际包状态和配置文件为准，不依赖旧的成功标记。失败会中止；完整运行环境不联网，不安装或启动第二套音视频服务。
- 未修改 Shell/WebUI 应用识别、按钮布局、Ctrl+V 或账户资料。程序专用规则只在独立适配层，Ubuntu 包名只在容器包管理工具。

## 部署一致性

`spinel-pkg` 继续沿用 `SPINEL_HELPER_BINS`；适配器配置沿用独立 CMake Runtime 安装及 `stage-ime.sh`；输入控制工具沿用输入法 Runtime。无新增宿主软件包、守护进程或文件清单项目。

已检查六条分发路径：ISO 包清单不需要增加宿主依赖，容器包在使用时安装；`docker/build-inside-container.sh`、`spinel-install`、`dev-deploy.sh`、`release-ota.sh`、`spinel-update` 继续通过现有清单和暂存入口分发上述文件。本轮不发布 OTA，也不把构建回归表述为完整 ISO 启动验收。

升级后，已有 Ubuntu 容器需在宿主终端执行一次：

```bash
spinel-pkg repair ubuntu
```

启动适配需完全退出旧飞书后重新启动才会改变已加载的 GTK 模块；重装客户端依赖不需要退出当前 OS。

## 自动回归与人工验收

自动覆盖：旧环境覆盖的清理、容器内重新注入环境后的清理、冷启动与 URI 参数原样传递、已知交接码与真实信号区分；客户端依赖首次安装、丢失配置恢复、重复修复免联网，以及更新/安装/后置检查失败。

中文输入通过私有 labwc 的 GTK 与 Electron 编辑器验证，不注入用户当前聊天框或使用真实剪贴板。真实应用仍需在修复环境下检查：

| 场景 | 验收要求 |
| --- | --- |
| 飞书聊天草稿 | `shurufa` → 输入法；`nh` → 你好；中文连续输入、退格重输正常 |
| 混输与粘贴 | `token` 英文候选；Ctrl+V 后立即输入中文，顺序正确且不漏字 |
| 会议 | 进入个人测试会议，保持至少 2 分钟；麦克风/扬声器可用，会议子进程不退出 |
| 屏幕共享 | 选择测试窗口，共享至少 30 秒，停止后再开一次；能看到画面且不崩溃 |
| 权限取消 | 取消选屏后会议仍可继续；重新共享可再次选屏 |
| Codex 与终端 | 原生中文输入及 Ctrl+V 保持原行为 |

操作前后比较 `coredumpctl list --since today`，并查看 `~/.local/state/spinelos/apps.log` 与 `~/.config/LarkShell/sdk_storage/log/`。转储含进程内存、应用日志可能含账户标识，报告只摘取必要栈和错误；不上传整份原始记录。

## 本轮结果（2026-12-11）

- Docker `spinelos-builder` 全目标构建通过；启用本机 Codex Electron 运行时探针后，51 项 CTest 中 50 项通过，网络命名空间集成测试因运行环境限制跳过。
- 容器修复后 `pw_context_new` 成功；`pw-cli info 0` 能连接宿主 PipeWire。重复执行正式 `spinel-pkg repair ubuntu` 无需联网。
- 本机启动适配器、输入控制工具及容器修复工具已更新并核对文件摘要；旧进程完全退出后，新飞书主进程不再继承 GTK 输入模块覆盖。GTK3 在 Wayland 与 X11 后端的自动输入上下文初始化检查通过。
- 用户反馈会议恢复正常，但完整重开后屏幕共享仍未通过。此时不再是缺少 `client.conf`：宿主日志出现 `no more input formats`。消费者请求 BGRA/RGBA/BGRx/RGBx 普通内存帧，提供方的普通内存格式为 RGB24，四字节格式只以带 modifier 的 DMA-BUF 提供，当前没有共同格式。

因此，本轮启动与依赖修复不能标记为“屏幕共享已解决”。后续需验证捕获后端的通用像素格式转换；不能用关闭安全沙箱、切回会破坏中文输入的启动方式或在 Shell 加入应用私有逻辑代替修复。类似的 DMA-BUF/SHM 互操作限制也有[上游应用实测报告](https://github.com/niri-wm/niri/issues/3415)，但本机结论以上述实际协商日志为依据。

在忽略的构建目录做过一次独立转换器实验：基于 PipeWire 上游 FFmpeg SPA 转换器补齐 RGB24/BGR24 格式映射，本地测试图样的 RGB24 → BGRx32 逐像素检查通过。仅向 Portal 后端临时注入该模块后，用户反馈不再闪退，但仍无画面；图中链路虽已进入 active，捕获源仍为 suspended，并出现旧客户端不支持 `PeerCapability` 的错误。因此实验未通过真实验收，没有纳入产品构建或部署清单；已删除临时 systemd override 并恢复原 Portal 服务环境。实验源码和本机原始转储均不提交。

后续需要在私有 PipeWire/labwc 会话中增加“RGB24 提供方 + 仅支持四字节内存帧的旧客户端”的端到端回归，验证实际产帧、尺寸协商、停止/重开和取消后，再确定通用捕获兼容方案。仅证明像素转换正确或链接 active 不足以发布。
