# ZMesh — 硬件无关模块化 Wi-Fi Mesh 控制端与 LuCI 25.12 界面

[![License: GPL-2.0-only](https://img.shields.io/badge/License-GPL--2.0--only-blue.svg)](LICENSE)
[![OpenWrt 25.12](https://img.shields.io/badge/OpenWrt-25.12-00B5E2.svg)](https://openwrt.org/)
[![C11 POSIX](https://img.shields.io/badge/C-POSIX%20C11-555555.svg)](#架构设计)

**ZMesh** 是一套完全脱离特定芯片、NPU 与厂商固件依赖的纯 POSIX C11 异构 Wi-Fi Mesh 控制平面与 OpenWrt 25.12 LuCI 插件。

通过将控制端拆分为 **主控守护进程 (`zmeshd`)** 与 **可裁剪混合协议翻译引擎 (`zmeshd-ir`)**，ZMesh 支持直接以原厂/零注入协议纳管多品牌 EasyMesh、OEM、QWRT/OpenWrt 及华硕 AiMesh 路由器，并允许按实际组网需求自由裁剪编入或动态加载（`.so`）协议模块。

---

## ZMesh 开源生态仓库

| 仓库 | 定位与职责 | 状态 |
| :--- | :--- | :--- |
| **[fxfall/zmesh](https://github.com/fxfall/zmesh)**（本仓库） | **控制端 + OpenWrt 25.12 LuCI**：包含 `zmeshd`、`zmeshd-ir`（7 个可裁剪静态/动态协议模块）、`zmesh-ctl` 与 `luci-app-zmesh`。 | 核心可用 / v1.1.0 |
| **[fxfall/zmesh-agent](https://github.com/fxfall/zmesh-agent)** | **受控端微代理底座**：面向无法走原厂/零注入协议的封闭路由器，经 SSH 部署后原生输出标准 EasyMesh R2 + WSC M1–M2，对接 `zmeshd` 时自动升级 `ZMesh-Ext v1`。 | 协议底座与 `qwrt` 统一兼容层就绪 |
| **[fxfall/zmesh-prplmesh](https://github.com/fxfall/zmesh-prplmesh)** | **原版 OpenWrt EasyMesh R2 Feed**：面向标准 OpenWrt 设备的 `prplMesh` 打包与辅助脚本基线。 | 已开源 |

---

## 功能矩阵与开发状态

| 能力模块 | 状态 | 说明 |
| :--- | :---: | :--- |
| `zmeshd` 控制平面守护进程 | ✅ 可用 | 纯 POSIX C11，零 `ubus`/`uci`/NPU 硬编码；Linux `AF_PACKET` + 内核动态 BPF 过滤（`0x893A`/`0x88CC` 等已加载模块注册的 EtherType）、内存凭据保险箱、1 小时解绑墓碑表、Unix Socket JSON-RPC 2.0 |
| `zmeshd-ir` 混合模块化翻译器 | ✅ 可用 | 支持 **静态裁剪内置 + 运行时 `dlopen` `.so` + 声明式 JSON 机型 Profile** 三级扩展；零依赖 `zmesh-agent` |
| WFA EasyMesh R1–R3+ & WSC 2.0 M1–M2 | ✅ 可用 | 完整 IEEE 1905.1a CMDU 编解码、AP-Autoconfiguration、RFC 3526 DH-1536 + AES-128-CBC + Authenticator WSC M1–M2 自动配网、802.11v Client Steering (`0x8014`) |
| 多厂商原厂 L2 协议模块 | ✅ 可用 | `easymesh`、`tplink_tpds` (`00:0A:EB`)、`zte_oem` (`00:19:C6`)、`zml2` 均支持按需裁剪或独立 `.so` 安装 |
| **零注入 QWRT / OpenWrt 模块 (`owrt_ubus`)** | ✅ 可用 | 无需向对端固件塞入任何二进制：基于 `0x88CC` LLDP 自动发现 + `uhttpd-mod-ubus` (`POST /ubus` JSON-RPC 2.0)，支持 QCA `qcawificfg80211` / MTK `mtwifi` / `nl80211` 射频与终端遥测、`uci.apply(rollback=true, timeout=30)` + `uci.confirm` 二阶段防失联无线同步及 `hostapd` / `hostapd_cli` 802.11v BTM 漫游引导 |
| **零注入 QMesh / 华硕 AiMesh 模块 (`aimesh`)** | ✅ 可用 | 无需修改对端固件：原生实现 `0x88CC` (`OUI F8:32:E4`) LLDP + `UDP 9999` 512B `asusdiscovery` + `TCP/UDP 7788` `cfg_mnt` 12B TLV + 零外部依赖 RSA-2048/AES-256-ECB/SHA256 握手，支持 QWRT `R26.12.20+` QMesh Node 与原厂华硕 AiMesh 子节点加密配网、无线同步、终端列表、`RAST` 802.11v 漫游引导、面板灯与远程重启/解绑 |
| 通用漫游硬件加速钩子 (`roam.d`) | ✅ 可用 | 漫游切换时自动触发 `/usr/libexec/zmesh/hooks.d/roam.d/*`，默认内置标准 `bridge fdb del`，外部平台可无侵入挂载加速脚本 |
| `luci-app-zmesh` (OpenWrt 25.12) | ✅ 可用 | 面向 OpenWrt 25.12 的管理界面（动态展示 7 个模块加载状态、零注入节点纳管与 ubus 重认证弹窗、标准英文源文案 + `po/zh_Hans/zmesh.po` 国际化）与 `ucode` `rpcd` 后端 |
| `zmesh-ctl` CLI & 可选 UDP Fallback | ✅ 可用 | 跨平台 Unix Socket JSON-RPC 命令行工具；支持 `adopt` L3 零注入凭据纳管及可选 UDP `19051` (`"ZM19"`) 穿透 |
| 对接 `zmesh-agent` (`zmesh-mod-zmesh-ext`) | 🚧 可选扩展 | `ZMesh-Ext v1` (`OUI 02:5A:4D`) 线缆协议规范与可选模块（详见 [`docs/ZMESH-EXT-V1-SPEC.md`](docs/ZMESH-EXT-V1-SPEC.md)） |

---

## 架构设计

```text
  LuCI 25.12 (luci-app-zmesh)   /   zmesh-ctl CLI   /   未来非 OpenWrt WebUI
                       │ (Unix Domain Socket JSON-RPC 2.0)
                       ▼
  ┌─────────────────────────────────────────────────────────────────────┐
  │ zmeshd (拓扑状态机 / 1905.1 WSC Registrar / 动态 L2 BPF / 凭据保险箱) │
  │   └── hooks.d/roam.d/*  (默认 bridge fdb，支持外部平台无侵入挂载)     │
  └──────────────────────────────┬──────────────────────────────────────┘
                                 │ ABI v1 内部接口 (零厂商硬编码渗透)
  ┌──────────────────────────────▼──────────────────────────────────────┐
  │ zmeshd-ir (协议翻译引擎：Wire / L3 RPC <-> Canonical IR)              │
  │   ├── [L2 原厂模块]   easymesh / tplink_tpds / zte_oem / zml2        │
  │   ├── [零注入模块]    owrt_ubus (QWRT/OpenWrt) / aimesh (QMesh/ASUS) │
  │   ├── [可选代理模块]  zmesh_ext (ZMesh-Ext v1, OUI 02:5A:4D)         │
  │   └── [热加载声明库]  /usr/share/zmesh/profiles/*.json               │
  └─────────────────────────────────────────────────────────────────────┘
```

### 协议模块按需裁剪与全量构建

所有 7 个协议模块均支持 **编译期静态裁剪** 与 **运行时独立 `.so` 子包安装**：

- **全量模式（默认）**：`CONFIG_ZMESH_BUILD_FULL=y` 将全部 7 个协议模块静态编入 `zmeshd`，开箱即用。
- **精细裁剪模式**：关闭 `CONFIG_ZMESH_BUILD_FULL`（若同时关闭 `CONFIG_ZMESH_ENABLE_DLOPEN` 则启用 `-DZMESH_STATIC_ONLY -Wl,--gc-sections`，未选模块的符号及 RSA-2048/AES-256-ECB 密码学原语将被链接器 100% 物理剥离），或按需仅安装 `zmesh-mod-owrt-ubus`、`zmesh-mod-aimesh`、`zmesh-mod-tplink-tpds` 等独立 `.so` 插件包。
- **双零注入共存优先级**：当 QWRT `R26.12.20+` 开启 QMesh (`role='node'`) 广播含 `OUI F8:32:E4` 的 LLDP 帧时，`aimesh` 模块以优先级 `92` 接管，`owrt_ubus` 自动退让（返回 `0`）；对于未含 QMesh 的旧版 QWRT 或原版 OpenWrt/ImmortalWrt，`owrt_ubus` 以优先级 `75` 接管。

---

## 仓库目录结构

```text
.
├── docs/
│   ├── ZMESH-EXT-V1-SPEC.md             # ZMesh-Ext v1 开放扩展协议规范 (OUI 02:5A:4D)
│   └── ZERO-INJECT-PROTOCOLS-DEDUCTION.md # 双零注入组件 64 轮逆向推演与 18 项反证台账
├── zmesh/                               # 核心控制端与翻译器软件包
│   ├── Makefile                         # OpenWrt 25.12 软件包与 7 模块 Kconfig 裁剪定义
│   ├── Makefile.standalone              # 脱离 OpenWrt 的独立 POSIX C11 构建与 4 套 ASAN 测试
│   ├── include/                         # 共享 common / crypto / 1905.1+LLDP / IR / ABI v1 头文件
│   ├── src/
│   │   ├── common/                      # 零依赖基础库、RSA-2048/AES-256/DH-1536 与 1905.1/LLDP 编解码
│   │   ├── translator/                  # zmeshd-ir 翻译器核心与条件编译内置注册表
│   │   ├── modules/                     # 7 个双模协议模块（内置 & 动态 .so 同源编译）
│   │   ├── profiles/                    # 声明式 JSON 机型 Profile
│   │   ├── daemon/                      # zmeshd 守护进程与 Linux AF_PACKET+BPF I/O
│   │   └── cli/                         # zmesh-ctl 跨平台 JSON-RPC CLI
│   ├── files/                           # OpenWrt UCI 配置、procd 服务与通用 roam.d 钩子
│   └── tests/                           # 控制器裁剪/全量测试 + owrt_ubus / aimesh 数字孪生测试套件
└── luci-app-zmesh/                      # OpenWrt 25.12 LuCI 界面软件包
```

---

## 快速开始

### 1. 脱离 OpenWrt 的独立 POSIX 构建与数字孪生验证（Linux / macOS）

```sh
# 全量构建并运行全部 4 套 ASAN+UBSAN 测试（含裁剪动态加载、owrt_ubus 与 aimesh 数字孪生反证）
make -C zmesh -f Makefile.standalone clean all

# 按需裁剪构建（示例：仅编入 EasyMesh + 两个零注入模块，不含 zmesh_ext）
make -C zmesh -f Makefile.standalone \
  ZMESH_BUILTIN_MODS="easymesh owrt_ubus aimesh" \
  ZMESH_DYN_MODS="" bins
```

### 2. 零注入节点纳管与常用运维命令

```sh
# 查看已加载的协议模块（7 模块内置/动态状态）
zmesh-ctl modules

# 零注入纳管原版 QWRT / OpenWrt 路由器（密码仅驻留 zmeshd 内存保险箱，不落盘）
zmesh-ctl adopt 192.168.1.2 --proto owrt_ubus --user root --pass 'YourAdminPassword'

# 零注入触发 QWRT QMesh (role=node) 或华硕 AiMesh 子节点发现与加密配网
zmesh-ctl adopt 192.168.1.3 --proto aimesh

# 查看已纳管节点并下发全网 Wi-Fi 意图同步（owrt_ubus 自动执行 30s 防失联 2PC 确认）
zmesh-ctl nodes
zmesh-ctl sync "MyHomeWiFi"

# 触发跨协议 802.11v 漫游引导（自动路由至 1905 BTM / ubus hostapd / AiMesh RAST）
zmesh-ctl roam AA:BB:CC:11:22:33 68:DB:54:AA:11:25
```

### 3. 原厂中兴 FTTR 从光猫（RoomPON，`zte_oem` 模块，默认关闭）

原厂从光猫（G1615 系列）上电后通过 RoomPON（TCP `23003`/`23002`）向主光猫登记。打开后，`zte_oem` 模块充当主光猫一侧：接受登记，下发 Mesh 开关、WAN 灯、主光猫 OUI/SN 和链路信息，并可查询从光猫的状态、终端、Wi-Fi 和光模块信息。没有单独的守护进程；登记并通过 zmesh 准入的从光猫显示为 zmesh 的节点。

编译选项 `CONFIG_ZMESH_ZTE_ROOMPON`（中兴平台默认编入，其它平台默认不编入，依赖 `json-c` 和 `zlib`）只决定是否编入，运行要另外打开：

```sh
uci set zmesh.roompon=roompon
uci set zmesh.roompon.enabled=1
uci commit zmesh
/etc/init.d/zmeshd enable
/etc/init.d/zmeshd reload

zmesh-ctl mod-call zte_oem '{"op":"status"}'
zmesh-ctl mod-call zte_oem '{"op":"list"}'
```

LuCI 在「网络 → Mesh 组网 → 原厂从光猫」（编入了 RoomPON 并装有 `zte_fttr` 配置时显示）。

- 默认只在 FTTR 主光猫（`zte_fttr.global.enabled=1`）上运行；`require_fttr=0` 取消这个条件。
- Mesh 关闭时 `zmeshd` 以 `--mgmt-only` 运行，只管理从光猫：不收发 1905，不改 Wi-Fi。
- RoomPON 不同步 Wi-Fi 名称和密码，这部分走 EasyMesh。
- 修改从光猫设置的操作默认拒绝，分别由 `allow_mf_set`、`allow_wifi_set`、`allow_reset` 打开，并且要带确认词；重启和升级没有开关，也要带确认词。例外：zmesh 节点操作里的射频设置只看 `allow_mf_set`。
- `perf`（ZSCP 性能数据，事件 44，调试用）默认会直接拒绝并说明原因：能力表里没有 44 时从光猫会丢弃应答。要用时在 `list master_cap` 里写全默认的事件（0-23、30-36、46，每个一项）并加上 44，再让从光猫重新登记（例如重启它）。G1615 只应答字段 6、7、9、18、19、20、23、24、33，其它字段会超时。
- 从光猫接受重启指令后显示为「重启中」（`rebooting`），重新登记或再次发来报文后恢复在线；如果它其实没有重启，最迟约两分钟后主动查询一次，有应答就恢复在线。
- **RoomPON 没有认证，登记时也不核对对方是否在光纤侧**：`br-lan` 上的任何主机都能登记成从光猫（原厂主光猫也不认证）。监听只绑定 `listen_device`（默认 `br-lan`）；登记的 MAC 要通过 zmesh 自己的准入（`wps_gate_1905`）才会成为 Mesh 节点。

---

## 开源协议

本项目基于 [GPL-2.0-only](LICENSE) 许可协议开源。
