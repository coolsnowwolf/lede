# Controlled Router Backend Modules (`src/backends/`)

本目录存放面向异构/闭源驱动受控路由器的硬件兼容层模块，每个模块实现 `include/zmesh_agent.h` 中的 `struct zmesh_agent_backend_ops` 接口，并在 `src/agent/zmesh_agent_modules.c` 中以编译期宏静态注册（严格零 `dlopen`、全函数栈帧 `<= 1536 B`）。

## 已实现模块

- **`backend_qwrt.c` (`id = "qwrt"`, 无缝兼容别名 `"qwrt-qcom"` / `"qwrt-mtk"`, 宏 `ZMESH_AGENT_MOD_QWRT`)**：
  - **目标平台（三合一统一 QWRT 兼容层）**：
    1. **QWRT Qualcomm (`qcawificfg80211` / QSDK 12.x)**：`ipq60xx`（`jdcloud_ax6600`、`jdcloud_ax1800-pro` 等）、`ipq807x`、`ipq50xx`、`ipq53xx`、`ipq95xx` 及 `sdxpinn`。
    2. **QWRT MediaTek (`mtwifi` / `mt_dbdc` / JEDI & Logan)**：`mt7981`、`mt7986`、`mt7988`（含单 `INDEX0` `ra0;rax0` / `apcli0;apclix0` DBDC 剖面与分号双频 `.dat`）。
    3. **QWRT Airoha + MediaTek 混合架构**：`an7581`（`an7581-bsp-eth` 有线 + PCIe `mt7916`/`mt7992` Wi-Fi）。
  - **核心能力（含 QWRT R26.12.20 `QMesh` 逆向吸收增强）**：
    - **双栈射频与 VAP 自动探测**：同时探测 `/sys/class/net/wifi0..7` -> `parent` 映射与大小写双路径 `/etc/{wireless,Wireless}/l1profile.dat` DBDC 槽位，自动识别 `5GL`/`5GH`/`6G` 物理子频段与 1x1 辅助 IoT 射频。
    - **QMesh 精髓吸收 (`FG-QMESH-01..12`)**：
      - 零 `fork` 16 字节二进制 `/sys/class/net/<br>/brforward` FDB + 四平台以太网驱动（`nss-dp`、`mtk_soc_eth`、`mt7530-mdio`、`an7581-bsp-eth`，含 VLAN/DSA `lower_*`）上联真值检测，实时驱动 `ZMesh-Ext` `link_tier` 遥测；
      - PPE/WOE 硬件加速安全的有线/无线回程防环（无线端口强制 `path_cost=1000`；在 `mt7916_ap` / `an7581-bsp-eth` 平台绝不开启破坏硬件加速的内核 STP，改由 `zmesh_qwrt_reconcile_backhaul_loop()` 在有线直通主路由时自动静默 `ApCliEnable=0`）；
      - 全射频 `cfg80211tool wifiX samessid_disable 1` 消除 QCA 同 SSID 中继算法抢占 WDS 对端；
      - 3 路径全局 `wpa_supplicant` 控制套接字自适应探测（`/var/run/wpad/wpa_supplicantglobal`、`/var/run/wpa_supplicant/global`、`/var/run/wpa_supplicantglobal`）；
      - 零 `fork` `AF_UNIX` `SOCK_DGRAM` 直连 `hostapd` 控制套接字快速通道（毫秒级 `RELOAD` / `BSS_TM_REQ`，异常自动回退 `hostapd_cli` 及全局 `wpa_cli REMOVE/ADD` 自愈）；
      - 针对 Linux 15 字符 `TASK_COMM_LEN` 截断的 `aimesh-*`（豁免 `aimesh-recover`）、`asusdiscovery`、`ssidsteering`、`mapd` 等竞争守护进程外科手术式 `SIGSTOP`/`SIGCONT` 冻结；
      - MTK 零断流热下沉（严格按 `AuthMode=WPA2PSKWPA3PSK` -> `EncrypType` -> `IEEE80211W` -> `WPAPSK` -> `Channel` -> **`SSID=` 最后提交**，彻底规避 QMesh 原生 `/sbin/wifi reload` 整卡断网黑屏）、多天线 `stainfo` 未接天线（`0`/`<=-110`）过滤、非中断 `AccessPolicy=2` 动态 ACL、以及漫游后 `bridge fdb del` + QCOM `ecm_db/defunct_all` + MTK `hnat_clear=1` 双平台硬件加速刷新；
      - 双栈快照 + 脱离式 `setsid()` 2PC 死人开关（`45s` / `110s` DFS）防刷砖自动回滚。
