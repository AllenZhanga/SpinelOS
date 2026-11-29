# 共享 Windows 兼容运行器

SpinelOS 的 Windows 程序入口优先复用 Steam 已安装的 Proton 及其对应的 Steam Linux Runtime，不再为每个程序复制运行器。解析 Steam 默认兼容工具、`compatibilitytools.d` 自定义工具和 `libraryfolders.vdf` 中的外置游戏库；按 Proton 的 `toolmanifest.vdf` 查找对应 Runtime。外置盘断开、Runtime 未装齐时，不会将该组合视为可用。

在 Steam 的「设置 → 兼容性」中选择共享默认运行器。Steam 游戏继续由 Steam 启动；系统的 `.exe` 打开、已安装 Windows 应用快捷方式和卸载入口使用同一个默认 Proton。没有完整 Proton 时，仍可使用已安装的系统 Wine。缺少兼容环境时，安装入口引导安装 Steam 和 Proton，不把 Steam 作为 Wine 商店条目的替身，以免卸载备用 Wine 时误删 Steam。

## 数据与依赖

- 运行器只保留共享安装，不复制至游戏目录或 Windows 应用环境。
- Steam 游戏各自保留 `steamapps/compatdata/<appid>`，保存注册表、设置与存档；不能为了省空间将它们合并或删除。
- 系统 Windows 应用继续使用 `~/.local/share/spinelos/wine-prefix` 的 C 盘。`windows-proton/pfx` 仅为指向它的链接，不复制已安装的游戏。
- 首次接入 Proton 前备份三个注册表文件至 `windows-proton/before-proton`，后续启动不覆盖原备份。若同一环境仍有其他运行器的 Wine server，拒绝切换，提示先正常关闭 Windows 应用。
- Steam Linux Runtime 是 Proton 的 Linux 依赖，不是另一套 Wine；按所选 Proton 的依赖保留。升级 Proton 后仍应由 Steam 安装与之匹配的 Runtime。

代理与中文字体仍经 `spinel-wine` 统一设置；Proton 自己管理匹配的 DXVK/vkd3d，不叠加备用 Wine 的 GPU DLL。系统代理同步范围仍仅限系统 Windows 应用环境，不改写各 Steam 游戏的注册表。

通过原生 CMake 构建并安装后即可使用新入口：

```bash
cmake -S desktop -B build/linux-amd64 -DCMAKE_BUILD_TYPE=Release
cmake --build build/linux-amd64 -j4
ctest --test-dir build/linux-amd64 --output-on-failure
sudo cmake --install build/linux-amd64
```

本机统一运行器是用户配置，不将第三方 Proton 版本硬编码到 ISO 或其他用户的默认设置。已安装 Wine 仍是独立系统软件包；不在普通用户的迁移流程中自动卸载它。
