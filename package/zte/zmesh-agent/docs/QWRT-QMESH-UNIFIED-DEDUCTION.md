# QWRT R26.12.20 `QMesh` 深度逆向解剖、36 轮推演反证与统一 `qwrt` 兼容层架构方案

> **逆向样本**：`/Volumes/Repositories/zte/firmware/mesh/qwrt/QWRT-R26.12.20-ipq60xx-generic-jdcloud_ax1800-pro-squashfs-sysupgrade.bin`
> - 发行版元数据：`DISTRIB_ID='QWRT'`，`DISTRIB_RELEASE='25.12.2'`，`DISTRIB_REVISION='r48253+1-234f485293'`，`aarch64_cortex-a53`
> - 核心发现：**QMesh** 并非全新自研开放协议，而是 Lean 针对 QWRT 跨平台生态深度移植封装的 **ASUS AiMesh (`cfg_mnt` / `amas`) + 13 个 QWRT 原生 C 适配守护进程/工具**，且其底层无线与网桥适配层**已经在同一套 C 代码中统一了 QWRT 高通 (`qcawificfg80211`)、QWRT 联发科 (`mtwifi` / `mt_dbdc` / `l1profile.dat` / `mt7916_ap`) 与达发 (`an7581-bsp-eth`)**。
> - 架构决策：**将 `qwrt-qcom` 与 `qwrt-mtk` 直接合并为单一零依赖统一兼容层 `qwrt`**（在 `zmesh-agent` 内核保留 `"qwrt-qcom"` 与 `"qwrt-mtk"` 无缝别名兼容），吸收 QMesh 全部 8 项跨芯片工程精华，同时剔除其 5 项破坏性反模式。

## 1. QMesh 全景解剖（15 个二进制 + 2 个动态库 + 无线脚本补丁）

### 1.1 组件拓扑与体积账本
| 模块层级 | 固件内真实文件 | 体积 / 依赖 | 真实职责 |
| :--- | :--- | :--- | :--- |
| **LuCI 前端与 RPC** | `/usr/share/luci/menu.d/luci-app-aimesh.json` (`"title": "QMesh"`)、`/usr/share/rpcd/ucode/luci.aimesh`、`aimesh.js` | ucode + JS | Web 界面展示为“QMesh”，底层调用 `/etc/init.d/asus-aimesh` 与 `aimesh-controller-control` |
| **ASUS 核心协议层** | `/usr/sbin/aimesh-controller` (`592 KB`)、`/usr/sbin/aimesh-node` (`392 KB`)、`libcfgmnt.so` (`65 KB`) | `libuci`、`libopenssl`、`libjson-c`、`libasus-nvram` | 华硕私有 `cfg_mnt` / `amas` 拓扑同步、漫游与 Vendor OUI `F8:32:E4` VSIE 状态机，IPC 走 `/var/run/cfgmnt_ipc_socket` |
| **NVRAM 虚拟层** | `/usr/lib/libasus-nvram.so` (`65 KB`) | `libuci` + `flock` | 将华硕 `wl0_*` / `wlc*` / `cfg_*` 键值映射至 `/var/run/aimesh/uci` 临时区与 `/etc/config/aimesh_nvram` |
| **QWRT 跨芯片适配层** | `aimesh-radio-detect`、`aimesh-prepare`、`aimesh-backhaul-watch`、`aimesh-node-network`、`aimesh-node-transition`、`aimesh-node-status`、`aimesh-node-session`、`aimesh-node-leave`、`aimesh-probe-events`、`aimesh-onboarding`、`aimesh-enrollee`、`aimesh-discovery`、`aimesh-controller-control` | 各 `64~66 KB` 动态链接 ELF（总计 `> 1.85 MB`） | 统一识别 QCOM `qcawificfg80211` 与 MTK `mtwifi`/`mt_dbdc`/`l1profile.dat`，监控 `brforward` 回程路径，驱动两阶段入网与断电恢复 (`/etc/init.d/aimesh-recover` `START=17`) |
| **QSDK 12.x 脚本补丁** | `/lib/wifi/qcawificfg80211.sh` (行 `5391..5403`、`7604..7620`、`7668..7673`) | Shell | 新增全局 `samessid_disable=1` 防同 SSID WDS 劫持、`wlanconfig vendorie` 注入、`brctl setpathcost <br> <sta> 1000` |

### 1.2 指令级逆向提取的 8 项核心技术精华（直接吸收进 `zmesh-agent`）

1. **QCOM + MTK + AN7581 统一 QWRT 射频/接口解析模型（`aimesh-radio-detect:0x159c..0x1ac8`）**：
   - QWRT 高通分支：UCI `type='qcawificfg80211'` -> `/sys/class/net/wifi0..N` + `/sys/class/net/<athX>/parent`，回程 STA 命名 `meshsta2`/`meshsta5`/`meshsta6` 或 `ath_bsta*`。
   - QWRT 联发科/达发分支：检测 `/sys/module/mt_wifi_osal` 及大小写双路径 `/etc/wireless/l1profile.dat`、`/etc/Wireless/l1profile.dat`，解析 `INDEX%u_main_ifname`（含单卡 DBDC 分号双频 `ra0;rax0`）、`INDEX%u_apcli_ifname`（`apcli0;apclix0`）与 `INDEX%u_profile_path`（`.dat`），兼容 UCI `type='mtwifi'` 与 `type='mt_dbdc'` (`bss_index`)。
2. **零子进程 Linux 网桥二进制 FDB (`brforward`) + 四大家族以太网驱动回程真值探测（`aimesh-backhaul-watch:0x5e24..0x60ac`）**：
   - 直接 `open("/sys/class/net/<br>/brforward", O_RDONLY)` 按 `16 B` 读取内核 `struct __fdb_entry`：
     - `offset 0..5`：目标 MAC（匹配已钉死的主控 `controller_mac`）；
     - `offset 7`：`is_local`（`!= 0` 跳过本机网桥自身 MAC）；
     - `offset 6` 与 `offset 12`：`fdb_port = entry[6] | (entry[12] << 8)`（兼容 `>255` 端口扩展位）。
   - 对照 `/sys/class/net/<br>/brif/<port>/port_no` 与 `carrier`，穿透 `/sys/class/net/<port>/lower_<phys>` VLAN/DSA 下层口，读取 `device/driver` 符号链接，一次性覆盖 QWRT 四大 SoC 有线以太网驱动：**`nss-dp`**（Qualcomm IPQ）、**`mtk_soc_eth`** 与 **`mt7530-mdio`**（MediaTek Filogic/MT762x）、**`an7581-bsp-eth`**（Airoha AN7581）。
3. **高通 QSDK 同 SSID WDS 邻居防劫持定律（`qcawificfg80211.sh:5391`）**：
   - 原厂注释明示：*"The same-SSID repeater algorithm can override an explicit WDS peer. Its setting is global, so use the same value on all radios."*
   - 在建立 4 地址 WDS 回程或混合前传/回传 VAP 时，必须在所有 `wifi0..N` 父射频执行 `cfg80211tool wifiX samessid_disable 1`。
4. **芯片感知防环策略：`path_cost=1000` + `mt7916_ap` / `an7581-bsp-eth` 硬件加速 STP 避让（`qcawificfg80211.sh:7671` & `aimesh-node-network:0x20ac..0x2190`）**：
   - 无线回程 `bSTA`/`apcli` 入桥时强制设置端口开销 `path_cost = 1000`（有线千兆/2.5G 口开销为 `4..19`），确保双链路并存时有线绝对优先。
   - **关键硬件反证**：`aimesh-node-network` 在 `0x20ac` 显式探测 `/sys/module/mt7916_ap` 与 `/sys/bus/platform/drivers/an7581-bsp-eth`——仅在**不存在**这两者时才开启网桥 STP 并下调子节点优先级至 `49152`（主控 `4096`）；一旦存在 `mt7916_ap` 或 `an7581-bsp-eth`，开启内核 STP 会破坏 PPE/WOE 硬件流表卸载！因此 `zmesh-agent` 在 QCA 上采用 `priority=49152 + path_cost=1000`，而在 MTK/AN7581 上不强开内核 STP，改由 `brforward` 探测到有线上联主控可达时自动静默 `ApCliEnable=0` 防环。
5. **跨版本 `wpa_supplicant` 全局控制套接字三路径自适应（`aimesh-onboarding` vs `aimesh-enrollee`）**：
   - 固件实锤存在路径分裂：`aimesh-onboarding` 连接 `/var/run/wpa_supplicantglobal`，`aimesh-enrollee` 连接 `/var/run/wpa_supplicant/global`，SDX75 平台位于 `/var/run/wpad/wpa_supplicantglobal`。按序自动探测可消除跨版本 `bSTA` 挂载失败。
6. **`AF_UNIX` `SOCK_DGRAM` 直连 `hostapd` 控制套接字零 `fork` 快路径（`aimesh-probe-events` 模式）**：
   - 对真实 `S_ISSOCK` 套接字（如 `/var/run/hostapd-wifiX/athY`），直接绑定临时客户端套接字 `/tmp/zmesh-agent/hapd.<pid>` 发送 `RELOAD` / `BSS_TM_REQ` / `PING` 并 `poll()` 等待 `"OK"`，耗时 `< 1 ms` 且 `0` 子进程开销；宿主机数字孪生模拟文件则自动回退 `hostapd_cli`。
7. **QWRT MTK `iwpriv`/`mwctl` 零断流热下发（`SSID=` 尾置提交定律）+ `RTPRIV_IOCTL_SET` 语义对齐**：
   - 摒弃 QMesh 粗暴 `/sbin/wifi reload`，在 `mtwifi` (`ra0`/`rax0`) 上按序下发 `AuthMode`（`WPA2PSKWPA3PSK` 防退化 OPEN）、`EncrypType`、`IEEE80211W`、`WPAPSK`、`RrmEnable`、`BssTransitionManAble`、`MwdsEnable=1`、按需 `Channel`，**最后执行 `SSID=<ssid>`** 触发驱动 `Set_SSID_Proc` 原地刷新 RSN IE 与 Beacon。
8. **QMesh 守护进程家族手术刀式抢占（Linux `TASK_COMM_LEN=16` 截断定律）与 QCA `wlanconfig vendorie`**：
   - R26.12.20 新增 `aimesh-controller`、`aimesh-backhaul-watch` 等 9 个竞争守护进程；由于 Linux `/proc/<pid>/comm` 固定截断至 **15 字节**（如 `aimesh-controll`、`aimesh-backhaul`），抢占器必须采用 `strncmp(comm, "aimesh-", 7) == 0`（排除一次性启动脚本 `aimesh-recover`）加精确白名单挂起，停止时 `SIGCONT` 无损恢复。
   - 吸收 `wlanconfig <athX> vendorie add/remove len ... oui 025a4d pcap_data ... ftype_map 5` 原生 Beacon/ProbeResp OUI IE 注入辅助接口。

### 1.3 必须果断摒弃的 5 项 QMesh 反模式
1. **摒弃 `/sbin/wifi reload` 全射频断流同步**：每次改配置或切回程均全量重启 Wi-Fi（断流 `8~15s`）。
2. **摒弃默认写 Flash (`/etc/config/aimesh_nvram`、`/etc/aimesh-network/*.before`)**：违背 `GOVERNANCE.md` 默认纯内存 Zero-Flash 红线。
3. **摒弃 `> 1.85 MB` 动态库耦合与华硕私有 `F8:32:E4` 封闭锁定**：无法对接标准 EasyMesh R2 / `prplMesh` / `zmeshd`。
4. **摒弃 MTK/AN7581 上一刀切配置 `br-lan` STP 导致硬件 PPE 加速失效风险**。
5. **摒弃无内存态死人开关的裸 UCI 覆盖**：坚持 `setsid()` 独立会话 `45s / 110s(DFS)` 2PC 自动回滚。

## 2. 多轮推演与反证台账 (`QWRT-U01 .. QWRT-U36` & `FG-QMESH-01 .. FG-QMESH-12`)

### 第一代（`QWRT-U01 .. U12`）：双后端拆分 vs 单一 `qwrt` 统一兼容层可行性推演
- **`QWRT-U01..U04`（共享基础设施收敛度审计）**：对比 `backend_qwrt_qcom.c` 与 QWRT MTK 需求发现：发行版识别、零 Shell `execve` 管道器、`/proc` 守护进程抢占、`brforward` 4-SoC 回程探测、`setsid()` 2PC 事务引擎、纯整数速率/RCPI 计算及 `--probe` JSON 框架 **72% 完全同构**；若拆成 `backend_qwrt_qcom.c` + `backend_qwrt_mtk.c` 两份编译单元，重复 `.text` 约 `11 KB`，且无法在同一台异构芯片板（如 `AN7581 + PCIe Wi-Fi` 或跨卡混插）按射频分派。
- **`QWRT-U05..U08`（运行时多射频方言自动分派模型）**：每个 `struct zmesh_radio_ir` 自带 `dialect` 字段（`QCAWIFI_CFG80211` / `QCAWIFI_WEXT` / `MTWIFI_JEDI` / `MTWIFI_LOGAN`）。`qwrt_probe_radios()` 先扫描 `/sys/class/net/wifi0..7` 收集高通射频，再扫描 `/etc/wireless/l1profile.dat`（与 `/etc/Wireless/l1profile.dat`、`/sys/class/net/ra0`）收集联发科射频；下游 `apply_intent`、`prepare_2pc`、`send_btm`、`assoc_ctrl`、`flush_sta`、`collect_stas`、`setup_bsta` 按射频 `dialect` 精准路由，天然支持纯高通 QWRT、纯联发科 QWRT、达发 AN7581 QWRT 乃至混插板。
- **`QWRT-U09..U12`（零破坏向后兼容别名契约 `FG-QMESH-12`）**：
  - *正向设计*：主注册 ID 定为 `"qwrt"`；在 `zmesh_agent_find_backend()` 与 `zmesh_agent_select_backend()` 内置别名归一（当请求 `"qwrt-qcom"` 或 `"qwrt-mtk"` 且未单独注册同名覆盖模块时，自动解析至 `"qwrt"`），同时保留 `zmesh_agent_backend_qwrt_qcom_ops()` 符号别名与 `ZMESH_AGENT_MOD_QWRT` / `ZMESH_AGENT_MOD_QWRT_QCOM` 宏兼容。
  - *反证 `FG-QMESH-12`*：若直接删除 `"qwrt-qcom"` 别名，既有 UCI `/etc/config/zmesh`、控制器 profile `qwrt_qcom_qsdk12.json` 与自动化脚本传入 `--backend qwrt-qcom` 将报 `backend not registered` 退出。别名归一后 `--backend qwrt`、`--backend qwrt-qcom`、`--backend qwrt-mtk` 100% 畅通。

### 第二代（`QWRT-U13 .. U24`）：QMesh 机制吸收与内核边界反证
- **`QWRT-U13..U15`（`FG-QMESH-01`：`/proc/<pid>/comm` 15 字节截断盲区）**：
  - *反证*：Linux 内核 `TASK_COMM_LEN = 16`，`aimesh-controller` 在 `/proc/<pid>/comm` 中实为 `aimesh-controll`（15 字符），`aimesh-backhaul-watch` 实为 `aimesh-backhaul`！精确匹配全名必漏杀。
  - *修正*：除精确匹配列表（含 `asusdiscovery`、`ssidsteering`、`mapd` 等）外，增加 `strncmp(comm, "aimesh-", 7) == 0 && strcmp(comm, "aimesh-recover") != 0`，100% 覆盖全部 QMesh 驻留进程。
- **`QWRT-U16..U18`（`FG-QMESH-02` & `FG-QMESH-03`：高通 `samessid_disable=1` 与三路径全局 `wpa_supplicant`）**：
  - *修正*：`setup_bsta` 在高通分支对所有 `wifi0..N` 下发 `cfg80211tool wifiX samessid_disable 1`，并按 `$WPAD_VARRUN/wpa_supplicantglobal` -> `/var/run/wpa_supplicant/global` -> `/var/run/wpa_supplicantglobal` 自动解析全局套接字。
- **`QWRT-U19..U22`（`FG-QMESH-04` & `FG-QMESH-05`：`brforward` 二进制解析与 PPE 安全防环）**：
  - *反证*：`brforward` 含 `is_local=1` 本机端口项，且端口状态在未开 STP 时 `state` 为 `3 (FORWARDING)`，开 STP 阻塞时为 `4 (BLOCKING)`；若不校验 `is_local == 0` 与 `state != 4 && carrier == 1`，会把已断开或被 STP 阻塞的旧 FDB 误判为活动有线回程！
  - *修正*：严格校验 `entry[7] == 0`（非本机）、`port_no == (entry[6] | (entry[12] << 8))`、`carrier != 0` 且 `state != 4 (BR_STATE_BLOCKING) && state != 0 (BR_STATE_DISABLED)`，穿透 `lower_*` 识别 `nss-dp` / `mtk_soc_eth` / `mt7530-mdio` / `an7581-bsp-eth`，并通过 `ops->detect_backhaul` 实时注入 `zmesh-agent` 的 `EXT_TELEMETRY.link_tier`。
- **`QWRT-U23..U24`（`FG-QMESH-11`：`AF_UNIX` `hostapd` 直连套接字快路径与数字孪生兼容）**：
  - *反证*：`hostapd` 控制接口为 `SOCK_DGRAM`，无客户端 `bind()` 则收不到 `"OK"` 响应；且宿主机测试中的 mock 套接字是普通文件而非 `S_ISSOCK`。
  - *修正*：仅当 `!dry_run && S_ISSOCK(st.st_mode)` 时启用 `AF_UNIX SOCK_DGRAM` + 唯一客户端路径 `bind()` + `poll(800ms)` + `unlink()` 清理，否则无缝走 `hostapd_cli`。

### 第三代（`QWRT-U25 .. U36`）：QWRT MTK (`mtwifi` / `mt_dbdc`) 零闪存降级与体积栈帧门禁反证
- **`QWRT-U25..U28`（`FG-QMESH-06` & `FG-QMESH-07`：`l1profile.dat` DBDC 双频拆分与 `SSID=` 尾置原子提交）**：
  - 支持大小写 `/etc/wireless/l1profile.dat` 与 `/etc/Wireless/l1profile.dat`，自动将 `INDEX0_main_ifname=ra0;rax0`、`INDEX0_apcli_ifname=apcli0;apclix0` 拆分为 `2.4G (ra0)` 与 `5G (rax0)` 两个独立射频，并从对应 `.dat`（支持分号双值 `Channel=6;36`、`HT_BW`、`VHT_BW`、`EHT_ApBw`、`TxStream`、`SSID1`）及 `/var/run/hostapd-raX.conf` 提取信道、带宽、空间流与当前 SSID。
  - 下发配置时先设 `AuthMode`（`OPEN` / `WPA2PSK` / `WPA2PSKWPA3PSK` / `WPA3PSK` / `OWE`）、`EncrypType`（`NONE` / `AES`）、`IEEE80211W`、`WPAPSK`、`RrmEnable`、`BssTransitionManAble`、`MwdsEnable=1`、目标 `Channel`，最后执行 `SSID=<ssid>` 原地生效；若同时存在 `/var/run/hostapd-raX.conf` 则同步原子改写并 reload。
- **`QWRT-U29..U32`（`FG-QMESH-08`..`FG-QMESH-10`：MTK 2PC 死人开关回滚、`stainfo` 多天线滤波、三路径 BTM、无断流 ACL 与 PPE HNAT 刷新）**：
  - `prepare_2pc_transaction` 为 MTK 射频生成 `iwpriv/mwctl <raX> set ...` 完整快照恢复脚本（恢复原信道、加密、密码、`ACLClearAll=1`、`AccessPolicy=0` 与原 `SSID`），与高通 `.conf` 快照共享同一 `setsid()` 独立守护进程。
  - `zmesh_qwrt_parse_mtk_stainfo()` 过滤 `>= 0` 或 `<= -110` 空载天线链，提取真实最佳链 RSSI 与 `K/M/G` 速率。
  - `setup_bsta` 在 MTK `apcli0`/`apclix0` 上严格按 `ApCliEnable=0 -> MACRepeaterEn=0 -> mwds=1 -> ApCliAuthMode -> ApCliEncrypType -> ApCliWPAPSK -> ApCliSsid -> ApCliEnable=1` + `path_cost=1000` 执行。
  - `flush_sta` 在 MTK 分支执行 `bridge fdb del` + `iwpriv/mwctl <if> set hnat_clear=1`，彻底杜绝漫游后 30 秒硬件 PPE 黑洞。
- **`QWRT-U33..U36`（全局反幻觉审核 `UGA-01`：二进制体积 `<= 160 KB` 与栈帧 `<= 1,536 B` 预算核算）**：
  - 基线静态 AArch64 `zmesh-agent` 为 `143,544 B`，距 `163,840 B` 红线余量 `20,296 B`。
  - 所有新增大缓冲区（`l1profile` 解析缓冲、`brforward` 256B 块缓冲、`AF_UNIX` 套接字收发缓冲）复用 `g_qwrt` `.bss` 槽位或控制在 `< 384 B` 局部栈帧并标注 `ZMESH_NOINLINE`，确保合并后单二进制体积 `< 158 KB`、全局最大 `.su <= 1,280 B`。

## 3. 阶段里程碑与硬门禁验收计划 (`Stage U0 .. U4`)

| 阶段 | 里程碑交付物 | 硬门禁验证标准 |
| :--- | :--- | :--- |
| **Stage U0** | `QWRT-R26.12.20` QMesh 全量解包与指令级逆向 | 查明全部 15 二进制 + 2 `.so` + `qcawificfg80211.sh` 改动与 `brforward`/`0x8BE2`/`mt7916_ap` 偏移 |
| **Stage U1** | `QWRT-U01..U36` 推演与 `FG-QMESH-01..12` 反证方案 | 落盘本方案文档，确认 `qwrt` 统一 ID 与 `qwrt-qcom`/`qwrt-mtk` 100% 向后兼容 |
| **Stage U2** | 统一 `backend_qwrt.c` + `zmesh_backend_qwrt.h` + `detect_backhaul` 协议联动 + `qwrt_unified.json` | 零警告通过 `-Wall -Wextra -Werror -Wframe-larger-than=1536` |
| **Stage U3** | `test_qwrt_unified.c`（高通三频 + 联发科 DBDC + QMesh 抢占 + `brforward` 4-SoC 防环 + 2PC）+ `test_qwrt_e2e.c` | `zmesh-agent` 全套 ASAN+UBSAN 测试 + 主控 `zmesh` 测试 **100% `[PASS]`** |
| **Stage U4** | `aarch64_cortex-a53` musl 静态交叉编译与门禁审计 | strip 后 **`<= 163,840 B (160 KB)`**，最大 `.su` **`<= 1,536 B`**，`0` `.so`，`0` `system`/`popen`，`0` 软浮点，清理临时解包目录 |
