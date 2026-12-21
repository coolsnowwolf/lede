# ZMesh Agent — 面向异构/受控路由器的 EasyMesh R2 + ZMesh-Ext v1 微代理与统一硬件兼容层

**`zmesh-agent`** 是一个零外部库依赖、严格静态编译（`-DZMESH_STATIC_ONLY`）的纯 POSIX C11 受控端微代理底座，专用于 **无法通过原厂协议正常加入 Mesh 的异构或闭源驱动路由器**。

通过在目标路由器 `/tmp`（纯内存 `tmpfs`，默认零 Flash 写入）经 SSH 部署单文件静态二进制 `zmesh-agent`（仅 `129.5 KiB`），目标路由器能够：

1. **被任意第三方 EasyMesh 控制器原生识别**：默认内置标准 **IEEE 1905.1a / WFA EasyMesh R2 + WSC 2.0 M1–M2**（支持多射频 `0x0003` / `0x8003` / `0x8007` / `0x800C` / `0x8014` / `0x8016` / `0x000A`），任何商业 EasyMesh 主路由、ZWRT `zte-meshd` 或 `prplMesh` 控制器均可直接发现并纳管。
2. **对接 `zmeshd` 自动升级增强模式**：在标准 1905.1 帧中携带 **`ZMesh-Ext v1`（IEEE LAA `OUI 02:5A:4D`）**；`zmeshd` 识别后自动升级为增强模式（Canonical IR 增量下发、脱离式 `setsid()` 2PC 死人开关自动回滚、精细 802.11k/v BTM 漫游引导、NSS-ECM / MTK-PPE 硬件加速表项同步刷新、HMAC-SHA256 防重放与 UDP `19051` `"ZM19"` 穿透）。

---

## 当前状态与统一 `qwrt` 兼容层 (`v1.2.0`)

| 模块 / 组件 | 适用固件与芯片平台 | 核心机制与关键反证保护 | 状态 |
| :--- | :--- | :--- | :--- |
| **Core + Net (`zmesh_agent_*`)** | Linux `AF_PACKET` (`0x893A` + 4 指令 Classic BPF) + UDP `19051` (`"ZM19"`) | 真实网桥 `AL-MAC` 自动绑定、WSC 双频 `0x0008` 5s 防重入锁、`ops->detect_backhaul` 实时上联真值遥测、商业控制器存活自动 Commit 2PC、原子 `/tmp/zmesh-agent/status.json` | 已完成 |
| **`qwrt`（统一兼容层，无缝兼容 `qwrt-qcom` / `qwrt-mtk` 别名）** | **QWRT R25/R26 全平台**：<br>1. **Qualcomm QSDK 12.x** (`IPQ60xx` `jdcloud_ax6600` / `ax1800-pro`, `IPQ807x`, `IPQ50xx`, `IPQ53xx`, `IPQ95xx`)<br>2. **MediaTek `mtwifi` / `mt_dbdc`** (`MT7981`, `MT7986`, `MT7988`)<br>3. **Airoha + MTK 混合** (`AN7581` `an7581-bsp-eth` + PCIe `MT7916`/`MT7992`) | 吸收 QWRT R26.12.20 **QMesh** 8 项底层精髓：16B `brforward` FDB + 四平台有线驱动真值检测、PPE 安全的有线/无线防环（`path_cost=1000` + `mt7916_ap`/`an7581` 免 STP 自动静默 `ApCli`）、全射频 `samessid_disable=1`、3 路径全局 `wpa_supplicant` 探测、零 `fork` `AF_UNIX` 直连 `hostapd` 控制面、15 字符 `aimesh-*` 外科手术式抢占、MTK `SSID=` 末尾提交零断流热下沉（规避 `/sbin/wifi reload` 黑屏）+ 双栈 `setsid()` 2PC 自动回滚、QCOM `ecm_db/defunct_all` + MTK `hnat_clear=1` 同步刷新 | 已完成（待实机联调） |

完整固件逆向取证、多轮代码推演与反证台账见：
- [`docs/QWRT-QCOM-DEDUCTION-AND-PLAN.md`](docs/QWRT-QCOM-DEDUCTION-AND-PLAN.md)（Stage Q0..Q4：60 轮 `QWRT-001..060` + `FG-QWRT-001..016`）
- [`docs/QWRT-QMESH-UNIFIED-DEDUCTION.md`](docs/QWRT-QMESH-UNIFIED-DEDUCTION.md)（Stage U0..U4：QWRT R26.12.20 `QMesh` 指令级反汇编、36 轮 `QWRT-U01..U36` + `FG-QMESH-01..12` 吸收与反模式剔除台账）

---

## 编译与静态交叉构建

```sh
# 1. 主机编译 + 6 套 ASAN/UBSAN 测试矩阵（0 后端基线 + WSC 裁剪 + QCOM 三频数字孪生 + QMesh/MTK DBDC/4-SoC 统一数字孪生 + L2/UDP E2E）
make -C zmesh-agent -f Makefile.standalone clean all

# 2. 纯 0 预置后端底座构建（不编译具体硬件后端）
make -C zmesh-agent -f Makefile.standalone ZMESH_MOD_QWRT=0 bin

# 3. 交叉编译零依赖静态 AArch64 二进制（面向 QWRT aarch64_cortex-a53，输出至 /tmp/zmesh-agent-build/aarch64/）
make -C zmesh-agent -f Makefile.standalone cross-aarch64
```

当前统一 `qwrt` (`v1.2.0`) AArch64 静态产物实测指标（`aarch64-openwrt-linux-musl-gcc 14.3.0 -Os -static`）：
- Stripped ELF 体积：**`132,624 B`（`129.52 KiB <= 160 KiB`，仅占 QMesh `>1.85 MB` 动态体积的 `1/14`）**，Gzip 体积 **`74,852 B`（`73.10 KiB`）**
- 最大函数栈帧（`.su` 含寄存器保存区）：**`1,184 B`（`<= 1,536 B`）**
- 动态库 / `dlopen` / `system()` / `popen()` / 软浮点符号：**全部为 `0`**，ELF 段页对齐 **`0x10000`（64 KB，通吃 4K/16K/64K 内核）**

---

## QWRT（高通 / 联发科通用）实机 SSH 调试手册（零刷砖 / 零 Flash 污染）

### 第 1 步：上传静态二进制至 `/tmp`（纯内存 `tmpfs`）

```sh
scp /tmp/zmesh-agent-build/aarch64/zmesh-agent root@<QWRT_ROUTER_IP>:/tmp/zmesh-agent
ssh root@<QWRT_ROUTER_IP> "chmod +x /tmp/zmesh-agent && /tmp/zmesh-agent --version && /tmp/zmesh-agent --list-backends"
```

### 第 2 步：只读探测 SoC 家族、多射频拓扑、有线/无线回程真值与关联终端

```sh
# 自动识别 family ("qcom" / "mtk" / "mixed")、QMesh 安装状态、ECM/HNAT/AN7581 状态、射频/DBDC 映射与上联回程
/tmp/zmesh-agent --probe

# 采集当前各 VAP (athX 或 ra0/rax0) 下的关联 STA 速率与校准后 RSSI/RCPI
/tmp/zmesh-agent --dump-stas

# 单步校验 brforward 16B FDB 回程真值与有线+无线防环对账（传入主路由网桥 MAC 可精确追踪端口）
/tmp/zmesh-agent --reconcile-backhaul <CONTROLLER_BR_MAC>
```

### 第 3 步：Dry-Run 预演与带双栈 2PC 死人开关的单步配置下发测试

```sh
# 1. 纯预演（不修改任何文件、不执行任何命令，仅打印将要执行的精确 QCA/MTK 命令流水）
/tmp/zmesh-agent --dry-run-intent --ssid "ZMesh-Test" --psk "TestMesh#2026" --akm psk2-sae --ch2g 6 --ch5g 149

# 2. 实机热下发（QCOM 走流式 hostapd.conf + AF_UNIX RELOAD；MTK 走 SSID= 末尾提交零断流 iwpriv/mwctl）
#    自动挂载 60 秒脱离式 setsid() 2PC 自动回滚守护，默认零 Flash 写入！
/tmp/zmesh-agent --apply-intent --ssid "ZMesh-Test" --psk "TestMesh#2026" --akm psk2-sae --deadman-sec 60 -v

# 3A. 确认无线连接正常后，手动提交 2PC 事务（解除 60 秒自动回滚）：
/tmp/zmesh-agent --confirm

# 3B. 或随时手动一键秒级回滚至修改前快照（同时恢复 QCOM hostapd 与 MTK AuthMode/Channel/SSID）：
/tmp/zmesh-agent --rollback
```

### 第 4 步：单步验证 802.11v BTM 漫游、硬件加速刷新与无线回程挂载

```sh
# 向指定 STA 发送 802.11v BTM 漫游请求（QCOM: ath0；MTK: ra0/rax0）
/tmp/zmesh-agent --test-btm <STA_MAC> <TARGET_BSSID> <TARGET_CH> ath0

# 刷新漫游离开 STA 的网桥 FDB + QCOM debugfs ecm_db/defunct_all + MTK PPE hnat_clear=1
/tmp/zmesh-agent --flush-sta <STA_MAC> ath0

# 无线回程子节点挂载测试（QCOM 自动全卡 samessid_disable=1 + 4addr WDS；MTK 自动 MWDS ApCli + path_cost=1000）
/tmp/zmesh-agent --setup-bsta wifi1 ath_bsta0 "ZMesh-Test" "TestMesh#2026" psk2-sae
# （MTK 机型示例：/tmp/zmesh-agent --setup-bsta rax0 apclix0 "ZMesh-Test" "TestMesh#2026" psk2-sae）
```

### 第 5 步：启动守护进程与主路由控制器联调

```sh
# 前台启动（--backend qwrt，旧脚本传 qwrt-qcom 或 qwrt-mtk 亦无缝等价）
# 自动 SIGSTOP 冻结冲突的 QMesh (aimesh-*) / ssidsteering / mapd（保留 wapp 与 ecm.ko），Ctrl+C 退出自动恢复
/tmp/zmesh-agent --bridge br-lan --backend qwrt -v

# 若跨三层或网桥隔离调试，可指定主路由 Controller IP 与 ZMesh-Ext 配对密钥：
/tmp/zmesh-agent --bridge br-lan --backend qwrt --controller-ip <CTRL_IP> --pair-psk "<SECRET>" -v

# 另开一个 SSH 窗口实时查看运行态、回程 link_tier 与多射频遥测 JSON：
cat /tmp/zmesh-agent/status.json
```

> **注意**：所有操作默认仅驻留 `/tmp` 与 `/var/run`，断电重启即 100% 恢复原厂固件初始状态；仅在实机验证全部稳定、确需跨重启保留 UCI 配置时，才附加 `--persist-uci` 参数。
