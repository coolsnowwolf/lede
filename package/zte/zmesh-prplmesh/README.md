# zmesh-prplmesh

面向主线 **OpenWrt / ImmortalWrt**（`mac80211`：`mt76` / `ath11k` / `ath12k` / `ath9k` / `ath10k` 等）的标准附加软件包 Feed，提供改良版 **EasyMesh R2 (`prplMesh 6.2.0`)** 与重置盲插自动接管脚本，支持刷机或恢复出厂设置后自动发现上游主路由、接管网络并自主配对组网。

## 包含软件包

| 软件包 | 版本 | 分类 | 许可证 | 说明 |
| :--- | :--- | :--- | :--- | :--- |
| `prplmesh` | `6.2.0-r2` | `Network` | `BSD-2-Clause-Patent` 等 | 适配主线 OpenWrt `hostapd` / UCI / `nl80211` 的 EasyMesh R2 Controller & Agent |
| `prplmesh-helper` | `1.1.0-r1` | `Network` | `GPL-2.0-only` | 重置盲插自动接管服务（`procd` + hotplug）及 `prplmesh-ctl` 模式管理脚本（`PKGARCH:=all`） |

## 编译集成方式（OpenWrt 24.10 / 25.12 & ImmortalWrt）

### 方式一：通过 `feeds.conf.default` 引入（推荐）

在 OpenWrt / ImmortalWrt 源码根目录的 `feeds.conf.default` 末尾添加：

```text
src-git zmesh_prplmesh https://github.com/fxfall/zmesh-prplmesh.git
```

更新并安装 Feed（需确保官方 `packages` Feed 已启用，编译 `prplmesh` 需使用其中的 `python3/host` 与 `python-yaml/host`）：

```bash
./scripts/feeds update packages zmesh_prplmesh
./scripts/feeds install -a -p packages
./scripts/feeds install -a -p zmesh_prplmesh
```

### 方式二：直接克隆到 `package/` 目录

```bash
git clone --depth=1 https://github.com/fxfall/zmesh-prplmesh.git package/zmesh-prplmesh
```

## `make menuconfig` 配置说明

在 `Network` 分类下勾选：

```text
Network --->
  <*> prplmesh-helper   # 自动选中 prplmesh + tcpdump + jsonfilter + ubus
    [*] Auto-adopt as wired EasyMesh Agent on reset/boot when upstream 1905.1 is detected
```

> **关于 `wpad`**：
> - `prplmesh-helper` 不强制绑定特定 `wpad` 变体，避免与目标默认的 `wpad-basic-mbedtls` / `wpad-mbedtls` / `wpad-wolfssl` 发生文件冲突。
> - 为保证 EasyMesh Multi-AP 与 WPS 自主配对生效，请在 `Network ---> WirelessAPD` 中取消 `wpad-basic-*`，改选完整版 `wpad-openssl`、`wpad-mbedtls` 或 `wpad-wolfssl`。

单包编译验证：

```bash
make package/prplmesh/compile package/prplmesh-helper/compile -j"$(nproc)" V=s
```

## 重置后自动接管与自主配对组网流程

1. **重置/刷机盲插自动接管**：
   - 将副路由任意有线口（WAN 或 LAN）用网线接入上游 EasyMesh R2 主路由 LAN 口；
   - 开机（`S98prplmesh-auto-adopt`）或热插拔（`99-prplmesh-auto-adopt`）探测到上游 IEEE 1905.1 (`0x893a`) 帧后，自动保存原始端口配置、并口入 `br-lan`、锁定出厂 AL-MAC、切换 DHCP 客户端、关闭本机 DHCP/RA 并启动有线 EasyMesh Agent；
   - 未检测到上游主路由时保持原独立路由配置 **0 修改**。
2. **自主配对组网**：
   - 上游主路由开启配对窗口 / WPS 后，副路由通过标准 WSC M1/M2 自动获取 SSID、密码与安全策略，并通过补丁 `180` 调用 `ubus call hostapd config_set` 即时热重载生效；
   - 后续重启免配对自动重连并恢复 Wi-Fi。

### `prplmesh-ctl` 常用命令

| 命令 | 说明 |
| :--- | :--- |
| `prplmesh-ctl adopt-wired` | 手动触发有线并口接管并切换为 EasyMesh Agent |
| `prplmesh-ctl standalone` | 依据原始记录或 `/etc/board.json` 恢复独立路由模式并锁定不自动接管 |
| `prplmesh-ctl auto-adopt [status\|check\|enable\|disable]` | 查看或控制自动接管状态 |
| `prplmesh-ctl controller <ssid> <key> [enc]` | 切换为 EasyMesh 主控 + 本地 Agent |
| `prplmesh-ctl agent [wired\|wireless]` | 切换为 EasyMesh Agent |
| `prplmesh-ctl wps` | 触发全射频 Multi-AP WPS PBC 配对 |
| `prplmesh-ctl status` | 查看运行状态与拓扑 |
| `prplmesh-ctl stop` | 停止并禁用 prplMesh，同时锁定不触发自动接管 |

## 仓库结构

```text
zmesh-prplmesh/
├── .gitignore
├── LICENSE                    # GPL-2.0-only
├── README.md
├── prplmesh/                  # prplMesh 6.2.0 OpenWrt 软件包（含 100~180 补丁）
│   ├── Makefile
│   ├── files/
│   └── patches/
└── prplmesh-helper/           # 重置盲插自动接管与模式切换辅助包
    ├── Makefile
    └── files/
```

## ZMesh 开源生态仓库

| 仓库 | 定位 | GitHub 地址 |
| :--- | :--- | :--- |
| **`zmesh`** | 主控端守护进程 `zmeshd`、可裁剪模块化翻译器 `zmeshd-ir`、`zmesh-ctl` 与 OpenWrt 25.12 `luci-app-zmesh` | https://github.com/fxfall/zmesh |
| **`zmesh-agent`** | 面向异构/封闭受控路由的零依赖 EasyMesh R2 + `ZMesh-Ext v1` 微代理底座（协议底座就绪，设备后端开发中） | https://github.com/fxfall/zmesh-agent |
| **`zmesh-prplmesh`**（本仓库） | 面向原版 OpenWrt / ImmortalWrt 的标准 EasyMesh R2 (`prplMesh 6.2.0`) 可选软件包 Feed | https://github.com/fxfall/zmesh-prplmesh |

## 致谢与许可证

- 上游源码：[prpl Foundation prplMesh](https://gitlab.com/prpl-foundation/prplmesh/prplMesh)；OpenWrt `nl80211`/UCI 初始适配致谢 Andrei Ovcharenko (`<a@krot.name>`)。
- `prplmesh/` 上游源码与补丁遵循 `BSD-2-Clause-Patent`、`BSD-3-Clause`、`ISC`、`MIT` 协议；仓库打包脚本与 `prplmesh-helper/` 遵循 `GPL-2.0-only`（见 [LICENSE](LICENSE)）。
