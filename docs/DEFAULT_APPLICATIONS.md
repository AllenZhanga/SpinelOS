# 默认应用

入口为「系统设置 → 默认应用」。第一版覆盖 HTTP/HTTPS 默认浏览器、文件夹、邮件链接，以及纯文本、Markdown、HTML、PDF、JPEG、PNG、WebP、SVG、MP3、MP4、MKV、ZIP。按实际文件类型分别选择，避免把应用没有声明支持的格式一并改掉。更细的文件关联仍可通过 Spinel Files 的「打开方式 → 设为默认」设置。

## 标准与运行环境

关联读取与写入使用已有 GLib/GIO 的 `GAppInfo` / `GDesktopAppInfo`，应用通过标准 `.desktop` 的 `MimeType`、`Exec`、`DBusActivatable` 等信息注册。没有新增默认应用守护进程、私有关联数据库或额外系统软件包。设置界面沿用按需启动的 GTK4/WebKitGTK 6.0 `spinel-webui`；关联模块仅依赖 `gio-unix-2.0`，不依赖 labwc 私有接口。

- 用户选择写入 `$XDG_CONFIG_HOME/mimeapps.list`（通常为 `~/.config/mimeapps.list`），供遵循相同标准的 GTK、Qt、`gio`、`xdg-open` 等应用读取。
- 新增浏览器回退放在 `/usr/share/applications/mimeapps.list`，低于新式与旧式用户关联；现有文件类型回退仍在 `/etc/xdg/mimeapps.list`。ISO、安装、热部署、OTA 和本机升级同步系统文件，均不向用户目录写默认应用；升级也不再执行强制设置默认文件管理器的 `xdg-mime default`。
- 保留标准优先级，包括已有的桌面专属 `gnome-mimeapps.list` / `spinelos-mimeapps.list`。若它们覆盖了通用用户配置，保存后会显示失败及实际生效值，不会报告虚假的成功，也不会改写其他桌面的配置。
- 默认浏览器同时设置 HTTP 和 HTTPS；两者不同会明确提示。HTML 文件独立设置，选择浏览器不会覆盖 HTML 编辑器。
- 可选列表来自已安装且声明支持对应类型的应用；没有可用应用时禁用选择并提示先安装。卸载后的无效默认由 GIO 按标准回退。

Linux 标准不能强制改变应用自己的私有设置：应用明确指定浏览器、内部预览、远程机器或独立容器的关联仍属于对应环境；不会修改第三方应用资源或把宿主机配置复制到远程系统。Portal 调用仍由现有 `xdg-desktop-portal` 后端处理，没有新增 Portal 后端。

标准来源：[MIME 配置搜索顺序](https://specifications.freedesktop.org/mime-apps/latest/file.html)、[默认关联解析规则](https://specifications.freedesktop.org/mime-apps/latest/default.html)、[Portal OpenURI](https://flatpak.github.io/xdg-desktop-portal/docs/doc-org.freedesktop.portal.OpenURI.html)。

## 打开入口

系统的通用浏览器按钮、网页链接、桌面文件与目录、文件管理入口、挂载目录、主题目录、Steam 兼容目录都读取标准关联。显式点击已固定的 Chrome/Firefox 图标仍启动该应用；「在 Spinel Files 中显示」和内置目录选择器仍履行其明确功能。

URI/路径交给 GIO 解析、按 `.desktop` 规则传参，不拼接 shell 命令。启动上下文保留当前桌面标识和系统代理环境。Chromium 系应用的 Wayland 输入参数仍由已有 flags 配置与显式应用启动逻辑提供，未改动输入法、按钮布局和终端 Ctrl+V。

## 回归验证

`spinel_default_apps` CTest 在独立 HOME/XDG 目录中使用真实 GIO：验证浏览器双协议、独立 HTML 关联、常见文件和目录启动、中文/空格/引号参数、拒绝无效选择、外部工具互操作、旧式用户关联优先级、桌面专属覆盖、卸载回退及 OTA 重启不重置默认。`spinel_system_ime_install` 安装迁移测试确认新系统 MIME 文件被安装且用户关联字节不变。Node 测试覆盖设置页导航、无候选/双协议分歧、保存等待、失败反馈和应用名称按纯文本渲染。

手工验收建议：在设置页选择浏览器和 PDF 阅读器，分别从系统网页入口、终端 `xdg-open https://example.com`、Spinel Files 打开 PDF；修改外部关联后切回设置页或点击「刷新应用」确认结果。执行系统升级后再次检查选择。
