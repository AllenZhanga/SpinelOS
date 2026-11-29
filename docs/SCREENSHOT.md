# 截图与标注

- `Ctrl+Shift+4` / `Shift+Print`：框选屏幕区域。
- `Print`：截取全屏。
- 系统设置和启动器的截图按钮使用相同流程。

选好截图区域后会打开「截图标注」，支持箭头、矩形框、文字、马赛克四种工具，使用统一矢量图标按钮，悬浮可查看中文用途说明。可以选颜色、调整线条粗细、文字字号和马赛克块大小。文字工具点击图片后输入，Enter 或「添加」确认；沿用系统中文输入法。拖动可向任意方向绘制，窗口缩放不改变导出图片的分辨率。

`Ctrl+Z` 撤销，`Ctrl+Shift+Z` / `Ctrl+Y` 重做，`Ctrl+S` 或「完成」保存。未确认文字时会提示先确认，避免漏掉正在编辑的标注。Esc 先取消正在绘制的形状或文字输入，再次按下可取消截图；已有标注时关闭窗口会询问是否放弃。

完成后的 PNG 保存在 `~/Pictures/Screenshots`，随后复制到 Wayland 剪贴板；剪贴板不可用时仍保留文件。取消和编辑失败不会导出原图。原始截图仅存放于当前账户可访问的临时目录，退出时清理；文件名包含随机后缀，连续截图不会互相覆盖。导出只包含绘制后的像素，不保存撤销历史。

## 命令与运行环境

```bash
spinel-screenshot area          # 框选后标注
spinel-screenshot full          # 全屏后标注
spinel-screenshot full --raw    # 直接保存并复制原图，不进入编辑器
spinel-screenshot area --annotate  # 保留原有参数写法
spinel-screenshot-editor input.png output.png
```

编辑器为自研 C++20 + GTK4/Cairo/Pango 原生程序，只在标注时启动，关闭即退出，不引入 WebKit、Satty、Swappy 或常驻服务。抓图依赖 Wayland 的 `grim`，区域选择使用 `slurp`，复制使用 `wl-copy`；均沿用现有系统软件包。PNG 编辑器本身不调用抓图协议。

`spinel-screenshot-editor` 退出码：0 已保存，2 用户取消，1 启动或读取失败。保存失败会保留编辑窗口，允许重试。缺少编辑器时不会静默复制原图，可显式使用 `--raw`。

ISO、安装、热部署、OTA 与本机升级均包含新编辑器。`spinel-screenshot` 也列入共享 helper 清单，保证应用级升级同时更新入口脚本。

## 验证

- `spinel_screenshot_document`：真实 Cairo/Pango 绘制，覆盖反向框选、箭头、中文、马赛克作用于已绘制内容、区域外像素保持、撤销/重做、导出分辨率、像素一致性、文件权限及保存失败清理。
- `spinel_system_ime_install`：按共享清单组装全部原生组件和 helper，验证升级安装白名单、可执行权限和用户数据保留，防止新组件在本机升级时被拒绝。
- `spinel_screenshot_flow`：隔离 HOME、临时目录及命令替身，覆盖区域/全屏入口、只复制标注结果、取消与失败不留下原图或半成品、明确的原图模式、剪贴板失败仍保存文件。
- 独立 headless labwc 会话中操作真实编辑器，验证四种工具、撤销/重做、保存，以及 Spinel 输入法在原生文字框中输入 `nihao` → `你好`。测试不操作当前桌面或真实剪贴板。
