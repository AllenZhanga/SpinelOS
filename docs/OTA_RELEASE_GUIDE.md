# SpinelOS 云端 OTA 与 Relay 服务端发布指南

本文档记录 SpinelOS 云端 OTA 更新包发布、`spinel-relay` 服务端升级及发布前后核对清单，确保每次迭代不会遗漏云端分发同步。

---

## 1. 服务架构：OTA 与远程沙箱共用 `spinel-relay`

SpinelOS 的**远程沙箱/云接力中继**与 **OTA 分发**由同一个 Go 服务端程序 [server/spinel-relay/main.go](../server/spinel-relay/main.go) 统一托管：

- **统一服务与端口**（定义于 [spinel-relay.service](../server/spinel-relay/deploy/spinel-relay.service)）：
  - `TCP/TLS :7443`：同时承接远程互联/沙箱中继信令与 `https://<server>:7443/ota/` 静态文件分发；
  - `UDP :7444`：STUN / 直连辅助端口；
  - 默认数据目录 `/var/lib/spinel-relay`，OTA 静态目录 `/var/lib/spinel-relay/ota`。
- **共用同一套鉴权**：
  - `spinel-relay` 默认开启 OTA 鉴权（`-ota-public=false`）；
  - 客户端 [ota.conf](../archiso/airootfs/etc/spinelos/ota.conf) 将 `OTA_BASE_URL` 留空，[spinel-update](../archiso/airootfs/usr/local/bin/spinel-update) 会自动读取 `~/.config/spinelos/relay.conf` 中的 `server_addr`、`device_id` 与 `token` 访问 `https://<server>:7443/ota/`。

---

## 2. 本地密钥与环境约定（严禁提交到 Git）

1. **`.env.local`**（已在 `.gitignore`）：配置默认 OTA 上传目标，避免每次手敲服务器地址：
   ```bash
   SPINEL_OTA_HOST=user@your-relay-server
   # 可选，默认 /var/lib/spinel-relay/ota
   # SPINEL_OTA_REMOTE_DIR=/var/lib/spinel-relay/ota
   ```
2. **签名密钥对**：
   - 私钥：`.secrets/ota-signing-key.pem`（ECDSA P-256，本地私有目录 `.secrets/`，禁止入库）。
   - 公钥：[archiso/airootfs/etc/spinelos/ota-pubkey.pem](../archiso/airootfs/etc/spinelos/ota-pubkey.pem)（入库并打包进 Live ISO、OTA 包及客户端 `/etc/spinelos/ota-pubkey.pem`）。
   - 发布脚本要求私钥与仓库公钥匹配，不生成、不覆盖任何信任密钥。缺少私钥时恢复受控备份；密钥轮换必须单独规划可信迁移，不能把误生成的公钥当成普通更新。

---

## 3. 发布流程速查

### 3.1 常规客户端更新：发布云端 OTA（最常用）

适用场景：修改了 `desktop/` C++ 原生组件、前端 `desktop/ui/`、`.desktop`/MIME/图标，或系统配置与脚本（`labwc`、主题、`start-spinel-desktop`、`spinel-install`、`spinel-update` 等）。

1. **确认本地代码已通过构建、单测并提交**：
   ```bash
   git status --short
   ```
2. **一键编译、打包、签名并上传到云端 OTA**：
   ```bash
   ./scripts/release-ota.sh
   ```
   常用可选参数：
   - 临时指定服务器：`./scripts/release-ota.sh --host user@server`
   - 仅本地打包不上传（产物输出至 `out/ota/`）：`./scripts/release-ota.sh --no-upload`
   - 自定义版本号 / 更新说明：`./scripts/release-ota.sh --version 0.1.150-abc1234 --notes "说明文案"`

`release-ota.sh` 会自动完成：
- 在 `spinelos-builder` 容器中编译 Release 全目标并运行 `ctest`；
- 剥离 ELF 调试符号、打包二进制、`ui/`、`assets/`、`full/` 系统配置及 `ota-pubkey.pem`；
- 生成 `latest.json`（含 SHA256 与提交信息）、使用 `.secrets/ota-signing-key.pem` 签名生成 `latest.json.sig`，并生成 `bootstrap.sh`；
- 通过 `ssh` + `sudo rsync --delete` 同步至 `${SPINEL_OTA_HOST}:${SPINEL_OTA_REMOTE_DIR:-/var/lib/spinel-relay/ota}/`。

### 3.2 升级云端中继服务：`spinel-relay`

适用场景：修改了 `server/spinel-relay/` 下的 Go 源码或 systemd 单元配置。

```bash
./scripts/build-relay.sh
scp -r out/spinel-relay-ubuntu-amd64 <user>@<server>:~/spinel-relay-pkg
ssh -t <user>@<server> 'cd ~/spinel-relay-pkg && sudo ./install-ubuntu.sh'
```

### 3.3 重新制作完整 Live ISO

适用场景：增删 Arch 系统软件包（`archiso/packages.custom.x86_64`）、调整 GRUB/Plymouth 底层引导或需要产出新装机镜像。

```bash
./scripts/build-iso.sh
```

---

## 4. 变更一致性同步清单

每当新增系统二进制、`.desktop` 入口、字体/主题/udev/polkit/systemd 等系统级配置时，需同步检查以下 6 处：

1. [archiso/packages.custom.x86_64](../archiso/packages.custom.x86_64)（Arch 软件包清单）
2. [docker/build-inside-container.sh](../docker/build-inside-container.sh)（Live ISO 权限与构筑）
3. [archiso/airootfs/usr/local/bin/spinel-install](../archiso/airootfs/usr/local/bin/spinel-install)（硬盘装机同步）
4. [scripts/dev-deploy.sh](../scripts/dev-deploy.sh)（开发机热部署）
5. [scripts/release-ota.sh](../scripts/release-ota.sh)（OTA 包收集清单）
6. [archiso/airootfs/usr/local/bin/spinel-update](../archiso/airootfs/usr/local/bin/spinel-update)（设备端解包与重启应用逻辑）

---

## 5. 发布后验证清单

1. **检查本地产物与远端清单**：
   ```bash
   cat out/ota/latest.json
   ```
2. **在已登录账号的 SpinelOS 客户端验证查新**：
   ```bash
   spinel-update check --json
   ```
3. **在客户端执行升级**（GUI 或 CLI）：
   - GUI：「系统设置 → 系统更新」或「应用中心」确认检测到新 `version` 与 `notes` 并可执行更新；
   - CLI：`sudo spinel-update upgrade --full --yes`；
   - 离线/未登录设备：`sudo spinel-update offline /path/to/spinelos-ota-*.tar.zst --full --yes`。

## 自研输入法默认切换后的打包约定

输入法 Runtime、授权默认词库及系统会话入口统一由 `scripts/stage-ime.sh` 暂存。ISO 构建直接安装到 airootfs；OTA 在构建容器内暂存后收集到包内 `usr/local/`；热部署与本机升级复用同一布局。设备端 `spinel-ime-install` 先校验新文件，再依赖检查卸载旧 Fcitx 包；不要重新添加旧输入法或 yaml-cpp 到包清单。

当前机器可从宿主机仓库运行 `./scripts/upgrade-local.sh`，增量构建并安装运行组件、默认词库和输入会话，然后重启。默认不编译测试程序，也不运行 CTest；需要完整验收时使用 `./scripts/upgrade-local.sh --verify`，全目标构建及 CTest 通过后才会暂存／安装。`--stage-only` 仅暂存、不安装，可与 `--verify` 组合。这是用户信任的本地源码安装，不绕过或修改 OTA 验签。提交和发布前仍按开发规范执行完整验证。发布机缺少既有签名密钥时，不得把本机升级描述成云端 OTA 已发布。

旧设备的首次切换需要先更新设备端 `spinel-update`：旧脚本只认识过去固定的 bin/full 清单，不认识新的 Runtime 布局。请先使用本机源码升级入口，或使用此发行包生成的 `bootstrap.sh`（它先安装新 updater，再调用 offline --full）。不要把这次格式迁移当作旧 updater 无需引导即可完成的普通热更新。已经切换的新版 updater 会拒绝缺少自研 Runtime 的旧包，避免旧云端清单把系统改回已删除的后端。


## 版本、安装与发布的边界

| 操作 | 结果 | 不会自动完成的事项 |
| --- | --- | --- |
| Git 提交／推送 | 代码进入仓库 | 不代表本机安装或云端 OTA 发布 |
| `scripts/upgrade-local.sh` | 本机运行组件增量构建及安装；`--verify` 增加全目标构建与 CTest | 不上传云端，不制作 ISO |
| ISO workflow / `scripts/build-iso.sh` | 制作新装／Live 镜像；先构建并运行 CTest | 不升级当前系统，不更新 OTA 服务 |
| `scripts/release-ota.sh` | 完整历史、干净提交、现有匹配密钥下打包签名，配置上传目标后发布 | 不替代客户端安装与发布后验收 |

默认版本为 `0.1.<完整 Git 提交数>-<commit>`。CI 获取完整历史；浅克隆须先 `git fetch --unshallow`，可信源码归档可显式提供 `SPINEL_BUILD_VERSION`。提交计数按单主线发布约定比较，不用于证明跨分支的祖先关系。在线检查只将数字版本更高的清单视为更新；等计数而来源不同、无法排序或云端更旧时均不自动替换。即使 `--full` 也不隐式降级；人工回退需显式 `--force`。JSON 的 `update_relation` 可区分 `newer/current/older/incomparable`。

在线更新缺少可信公钥或 OpenSSL 时停止，不降级为无验签模式。首次迁移应使用可信本地源码／安装介质，或来自已验证 HTTPS 源的本地 bootstrap；bootstrap 用既有可信公钥验证清单签名，再验证包的 SHA256，不能从同一个未认证下载中建立新的信任根。自签名 TLS 应先配置受信任证书，不使用 `curl -k | sudo bash`。

管理员直接指定的 `offline` 包仍按可信本地安装输入处理；单独的 SHA256 不是来源认证。普通用户的离线分发应进一步统一为“包 + 签名清单”的验签入口。

本次增加 `spinel_ota_release` 隔离回归：新旧版本判定、`--full` 降级拒绝、缺失／损坏签名与公钥、bootstrap 验签、发布密钥缺失／不匹配以及脏工作区拒绝。测试使用临时密钥和本地文件源，不连接真实 OTA，也不调用系统安装或 sudo。
