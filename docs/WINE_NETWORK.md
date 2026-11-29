# Wine 代理与 Fake-IP 联网

SpinelOS 启动 Windows 程序时，统一读取系统当前生效的代理：优先使用系统设置中的代理，关闭时读取外部 GSettings 代理。每次启动刷新子进程的代理环境变量，并同步共享 Wine 环境中的 WinINET、IE 连接设置和 32/64 位 WinHTTP 默认代理。代理关闭后会清除旧设置；系统代理切换时，桌面也会刷新已创建的共享环境。已运行程序可能缓存连接设置，需要重启程序。

同步仅针对 SpinelOS 管理的原有 `~/.local/share/spinelos/wine-prefix` 和已就绪的应用独立环境 `~/.local/share/spinelos/windows/apps/<id>`，不修改 Steam 游戏的 Proton 环境或用户自行管理的其他 Wine 环境。HTTP 代理与 SOCKS 代理按各自协议写入；WinHTTP 默认代理仅支持 HTTP 端点。带认证信息的 URL 保留在进程环境中，不写入 Windows 代理端点。PAC 自动配置、应用内自行指定的代理和强制直连不由这些注册表设置接管。

`spinel-proxy-route.service` 处理另一种情况：DNS 已返回 Fake-IP，但代理 TUN 缺少有效路由。服务先订阅内核 netlink 的链路、IPv4 地址和路由事件，再检查实际连接且已启用的 TUN；短时间的重复事件合并后重新检查，正常空闲时不再周期启动 `ip` 子进程。当且仅当一个 TUN 使用 `198.18.0.0/15` 地址时，在主路由表为对应 `/16` 补充指向它的路由。因此忽略系统 HTTP 代理的程序也能将 Fake-IP 流量送到代理核心。没有 TUN、使用其他 Fake-IP 地址池或同时存在多个候选 TUN 时，不猜测出口，需要代理软件提供正确路由。

事件通知溢出或截断时会重新读取完整状态，不依靠增量消息修改路由。查询失败不会被视为“没有 TUN”并据此清除已有路由；失败操作按 1/2/4/8/16/30 秒退避重试，成功后取消重试，新的网络事件可以提前触发检查。netlink 监听故障会退出并由原有 systemd 服务重启。事件触发的检查仍使用 `iproute2`，没有替换路由规划或增加网络配置管理器。

服务使用协议编号 `242` 和 metric `42760` 标记自己的路由，只清理带这两个标记的对应 Fake-IP 路由。代理断开、切换或服务正常停止时会清理；不会修改默认路由、局域网路由、DNS、代理配置文件或代理私有路由表。该目的地址路由作用于系统全部应用，Steam 配置保持原样。

## 构建与安装

```bash
cmake -S desktop -B build/linux-amd64 -DCMAKE_BUILD_TYPE=Release
cmake --build build/linux-amd64 -j4
ctest --test-dir build/linux-amd64 --output-on-failure
sudo cmake --install build/linux-amd64
```

默认安装到 `/usr/local` 时，CMake 自动注册并启用服务；`DESTDIR` 打包安装不会启动服务。安装后重新登录桌面并重启 Windows 程序。系统需要 `iproute2`，Live ISO、安装器、开发部署和更新载荷已同步包含此组件。

```bash
systemctl status spinel-proxy-route.service
journalctl -u spinel-proxy-route.service -b
/usr/local/bin/spinel-proxy-route --dry-run
ip -4 route show proto 242 table main
```

停用路由补齐可执行 `sudo systemctl disable --now spinel-proxy-route.service`，正常停止会移除服务管理的路由。Wine 的代理同步仍随系统设置生效。

CTest 包含代理开关、端口切换、重复同步、过期快照、失败重试和路由规划测试，以及独立用户／网络／挂载命名空间中的真实 TUN 路由生命周期测试。后者覆盖路由被删除后的修复、地址变化、链路重启、空闲时不启动查询子进程、查询失败时保留路由及无新事件时恢复重试，并验证正常停止只清理自有路由。故障注入仅将私有包装器挂载到隔离命名空间的 `ip` 路径，不替换宿主机文件或更改真实网络；不支持这些命名空间的构建环境会跳过该项。

本次事件监听回归在旧轮询实现上明确失败于“空闲仍启动查询子进程”（`build/proxy-event-before.log`）。新实现通过最终全目标构建与 28 项 CTest（`build/proxy-ime-reviewed-{build,test}.log`），也通过开启泄漏检查的 ASan/UBSan 独立构建及同一隔离网络测试（`build/proxy-event-asan-{build,test}.log`）。原服务已经允许 AF_NETLINK，六条分发路径继续安装同名二进制和服务，无新增系统依赖。
