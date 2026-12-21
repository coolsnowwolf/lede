# `zmeshd-ir` 双零注入协议组件（`owrt_ubus` + `aimesh`）多轮逆向推演、反证台账与分阶段里程碑方案

- **落盘范围**：`/Volumes/Repositories/zte/zmesh/package/zmesh`（纯 POSIX C11 控制器 `zmeshd` + 模块化翻译引擎 `zmeshd-ir` + 动态插件 `zmesh-mod-owrt-ubus` / `zmesh-mod-aimesh`）
- **物理隔离红线**：严禁修改 `sr1010-build/immortalwrt*`（Slot A/B/C/D/Z）及 `npu-sdk*`；所有构建产物与测试临时文件严格隔离在 `/tmp/zmesh-controller-build/`；保持 `package/zmesh-agent` 现有 `6/6` 测试套件完好无损。
- **核心目标**：无需向目标 QWRT / OpenWrt / 华硕 AiMesh 子路由刷入或上传任何 `zmesh-agent` 二进制文件（100% 零注入），直接在主路由 `zmeshd-ir` 中通过两个可选编译/动态加载协议组件完成发现、认证建链、无线配置同步（含 2PC 防失联回滚）、客户端信号遥测与 802.11v / 漫游引导。

---

## 一、双零注入协议固件级取证基线（`Stage Z0` 封板结论）

### 1.1 组件一：`owrt_ubus`（原生 QWRT / OpenWrt / ImmortalWrt 零注入协议）
- **二层零配置发现（IEEE 802.1AB LLDP `0x88CC`）**：
  - QWRT 全系（含无 QMesh 的旧版 `R26.12.05` 与新版 `R26.12.20`）及启用 `lldpd` 的 OpenWrt 默认运行 `/usr/sbin/lldpd`（`/etc/init.d/lldpd START=90`），周期广播 `0x88CC` LLDPDU，携带 `Type 1`（Chassis ID MAC）、`Type 5`（System Name 主机名）、`Type 6`（System Description，如 `"QWRT 25.12.2 ..."` / `"OpenWrt ..."` / `"ImmortalWrt ..."`）与 `Type 8`（Management Address IPv4/IPv6）。
  - `zmeshd_net.c:attach_ethertype_bpf` 已原生放行 `[0x893A, 0x88CC]` 双以太网类型。
- **三层控制与遥测通道（`uhttpd-mod-ubus` `HTTP POST /ubus` JSON-RPC 2.0）**：
  - QWRT `/etc/config/uhttpd` 默认监听 `0.0.0.0:80`（`rfc1918_filter=1` 允许局域网私网访问），加载 `/usr/lib/uhttpd_ubus.so` 暴露 `/ubus` JSON-RPC 2.0 端点。
  - `/etc/config/rpcd` 中 `root` 账户具备 `list read '*'` 与 `list write '*'` 完整权限：通过 `["00000000000000000000000000000000", "session", "login", {"username":"root","password":"<user_configured_pw>"}]` 获取 32 字符 `ubus_rpc_session` 后，即可纯结构化调用：
    1. `system.board`：精准获取 `board_name`、`model`、`release.distribution`、`release.version`、`system`；
    2. `network.wireless.status` + `iwinfo.devices` + `iwinfo.info`：自动识别 QWRT 高通 `qcawificfg80211`（`wifi0`/`ath0`）、QWRT 联发科 `mtwifi`/`mt_dbdc`（`ra0`/`rax0`）与主线 `mac80211`（`phy0-ap0`/`wlan0`），提取频段、信道、频宽、`txpower`、BSSID、SSID；
    3. `uci.get` + `uci.set` + **`uci.apply({"rollback":true,"timeout":30})`** + **`uci.confirm({})`**：利用 `rpcd` 原生 C 级 30 秒死人开关实现零脚本注入的 **2PC 自动回滚**；
    4. `iwinfo.assoclist`：采集关联 STA MAC、RSSI (`dBm`)、上下行物理速率 (`kbps -> Mbps`) 与在线时长；
    5. `hostapd.<ifname>.bss_transition_request` / `del_client`（主线 `wpad`）及结构化 `file.exec` `argv` 数组回退调用 `/usr/sbin/hostapd_cli`（兼容未链接 `libubus.so` 的 QWRT `qca-hostapd`，零 Shell 拼接）。

### 1.2 组件二：`aimesh`（原生 QWRT QMesh `R26.12.20+` 与华硕 AiMesh `cfg_mnt` 零注入协议）
- **二层与三层双通道发现**：
  1. **`UDP 9999` `IBOX_COMM_PKT`（`asusdiscovery` / `aimesh-discovery`）**：
     - 固定 **`512` 字节**报文（`cmp x1, #0x200`）；
     - 请求头 `pkt[0..7] = [0x0C, 0x15, 0x1F, 0x00, tx_le32]`；
     - 响应头 `pkt[0..7] = [0x0C, 0x16, 0x1F, 0x00, tx_le32]`，`pkt[0x88..0xA7]` 为 `NetMask[32]`，`pkt[0xA8..0xC7]` 为 `ProductID[32]`（如 `"QWRT"` / `"RT-AX86U"`），`pkt[0xC8..0xE7]` 为 `SSID[32]`（非空且不含 `<` `>`），`pkt[0xF9..0xFE]` 为 6 字节单播二进制 MAC（`pkt[0xF9] & 1 == 0`），`pkt[0xFF]` 为运行模式（`3`=Node/RE，`4`=CAP），`pkt[0x110..0x111]` 为小端魔数 **`0x8082`**，`pkt[0x112..0x113]` 为 `0x0008`（待配对）或 `0x0088`（已入网/主路由）。
  2. **`0x88CC` LLDP 厂商扩展 TLV（OUI `F8:32:E4`）**：携带 `Type 127` + `OUI F8:32:E4` 组织特定子类型，区分启用了 QMesh/AiMesh 的节点与普通 OpenWrt `lldpd` 节点。
- **`cfg_mnt` `TCP 7788` + `UDP 7788` 帧封装与密码学真值**：
  - **12 字节外层/内层统一 TLV 头**：`[be32_type, be32_len, be32_crc32_raw0]`；其中 `crc32_raw0` 采用反射多项式 `0xEDB88320`、**初值 `0x00000000` 且末尾不取反**（`aimesh-node` `0x9d90..0x9db8` 机器码实证）。
  - **精确 TLV 编号表（`{uint64_t id, const char *name}` @ `0x61a78`）**：
    - `0x01=REQ_KU`, `0x02=RES_KU`, `0x03=REQ_NC`, `0x04=RES_NC`, `0x05=REP_OK`, `0x06=ACK_OK`, `0x07=RES_NAK`
    - `0x08=REQ_CHK`, `0x09=RSP_CHK`, `0x0A=ACK_CHK`, `0x0D=REQ_NTF`, `0x0E=RSP_NTF`
    - `0x0F=REQ_JOIN`, `0x10=RSP_JOIN`, `0x11=ACK_JOIN`, `0x12=REQ_RPT`, `0x13=RSP_RPT`
    - `0x14=REQ_GKEY`, `0x15=RSP_GKEY`, `0x16=ACK_GKEY`, `0x19=REQ_WEVENT`, `0x1A=RSP_WEVENT`
    - `0x1B=REQ_STALIST`, `0x1C=RSP_STALIST`, `0x24=REQ_CLIENTLIST`, `0x25=RSP_CLIENTLIST`
    - `0x37=REQ_CHANGED_CONFIG`, `0x38=RSP_CHANGED_CONFIG`
  - **RSA-2048 + `AES-256-ECB` 会话密钥建链**：
    1. Node -> Controller (`TCP 7788`): `Outer 0x01 (REQ_KU)`；
    2. Controller -> Node: `Outer 0x02 (RES_KU)` 内嵌 `Inner 0x02 (KU)`（Controller RSA-2048 PEM 公钥 `-----BEGIN PUBLIC KEY-----`）；
    3. Node -> Controller: `Outer 0x03 (REQ_NC)`，负载为 RSA-2048 PKCS#1 v1.5 公钥加密的 `88 B` 明文：`Inner 0x01 (KM, 32B)` + `Inner 0x02 (NC, 32B)`；
    4. Controller -> Node: 生成 32B `NS`，计算 **`SK[32] = SHA256(KM[32] || NC[32] || NS[32])`**，将 `Inner 0x02 (NC, 32B) || Inner 0x03 (NS, 32B)` 用 **`AES-256-ECB` + PKCS#7（密钥=`KM[32]`）** 加密后封装为 `Outer 0x04 (RES_NC)` 返回；
    5. Node -> Controller: `Outer 0x05 (REP_OK)` -> Controller -> Node: `Outer 0x06 (ACK_OK)`；
    6. 后续 `REQ_JOIN (0x0F)`、`REQ_GKEY (0x14)`、`REQ_RPT (0x12)`、`REQ_STALIST (0x1B)`、`REQ_CLIENTLIST (0x24)` 使用 `AES-256-ECB(SK)` 传输 JSON；Controller 主动推送配置变更、节点控制（`reboot`/`ctrl_led`/`leave`）与漫游引导（`RAST` `EID/STA/TARGET_AP/BLOCK_TIME`）通过 `UDP 7788` `Outer 0x0D (REQ_NTF)` 下发。

---

## 二、4 代 64 轮推演摘要与 18 项反证墓碑台账（`FG-ZIR-01 .. FG-ZIR-18`）

### 2.1 四代推演主线
- **Gen 1（R01..R16）：`zmeshd-ir` ABI v1 无损兼容、LLDP 双协议消歧与三层节点生命周期**
  - 推演焦点：如何在不破坏 `ABI v1`（`sizeof(struct zmesh_mod_desc)` 恒等校验）和零厂商硬编码边界的前提下，让原本面向二层 `0x893A` 帧的 `zmeshd` 支持三层非阻塞协议状态机、凭据下发、三层漫游触发与解绑防复活。
- **Gen 2（R17..R32）：`proto_owrt_ubus` 非阻塞 HTTP/1.1 JSON-RPC 2.0 状态机与原生 `rpcd` 2PC 回滚**
  - 推演焦点：单线程 `500 ms` 事件循环防阻塞、`uhttpd-mod-ubus` 会话过期自动续期、密码错误防爆破熔断、QWRT QCA/MTK/mac80211 多方言 UCI 映射与 `uci.apply(rollback=true)` 死人开关。
- **Gen 3（R33..R48）：`proto_aimesh` 零外部密码库纯 C11 `RSA-2048` + `AES-256-ECB` + `CRC32-Seed0` 状态机**
  - 推演焦点：无 OpenSSL 依赖实现 2048-bit 蒙哥马利/大数模幂与 DER SPKI PEM 编码、12B 非反转初值 0 CRC-32、512B `UDP 9999` 严格校验及 `TCP/UDP 7788` 完整状态机。
- **Gen 4（R49..R64）：双组件同驻优先级、栈帧安全预算（`<= 1536 B`）、编译期裁剪矩阵与沙箱数字孪生测试架构**
  - 推演焦点：同机同时加载 7 个模块（`easymesh` + `tplink_tpds` + `zte_oem` + `zml2` + `zmesh_ext` + `owrt_ubus` + `aimesh`）时的无冲突路由、`AF_UNIX` 传输注入数字孪生测试及 AArch64 交叉编译校验。

### 2.2 反证墓碑台账（`FG-ZIR-01 .. FG-ZIR-18`）

| 墓碑编号 | 原初直觉假设（被推翻） | 反证证据与致命后果 | 封板修正法则 | 验证里程碑 |
| :--- | :--- | :--- | :--- | :--- |
| **`FG-ZIR-01`** | 在 `struct zmesh_mod_desc` 中新增三层回调字段 | `zmeshd_ir.c:36` 强校验 `desc->struct_size == sizeof(struct zmesh_mod_desc)`，改动结构体大小会直接破坏 ABI v1 已编译 `.so` 插件 | 保持 `struct zmesh_mod_desc` 与 `struct zmesh_proto_ops` 尺寸 100% 不变；仅新增 `ZMESH_MOD_CAP_AGENTLESS_L3` 位标记、`zmesh_action_kind_t` 枚举值与 `zmesh_mod_host_api` 尾部宿主辅助回调 | Stage Z2 |
| **`FG-ZIR-02`** | `owrt_ubus` 与 `aimesh` 同时匹配所有 `0x88CC` LLDP 帧 | QWRT 开启 QMesh 后同时发含 `F8:32:E4` 的 LLDP；若无评分消歧，`owrt_ubus` 与 `aimesh` 会争抢同一节点 `proto_id` | 严格评分分层：`0x88CC` 含 TLV `127` OUI `F8:32:E4` 时 `aimesh` 得 `92` 分、`owrt_ubus` 返回 `0`；不含 `F8:32:E4` 且 `SysDescr` 匹配 `QWRT/OpenWrt/ImmortalWrt/LEDE` 时 `owrt_ubus` 得 `75` 分；第三方交换机 LLDP 双双返回 `0` | Stage Z2/Z3/Z4 |
| **`FG-ZIR-03`** | 直接用以太网帧头 `rx->src_mac` 作为 LLDP 节点的 `al_mac` | 多口软路由/交换芯片各网口 MAC 可能相对 `br-lan` 递增，导致二层 LLDP 与三层 `/ubus` / `cfg_mnt` 上报的 `br-lan` MAC 分裂成两个节点 | `zmesh_lldp_parse()` 优先提取 `Chassis ID (Subtype 4)` 单播非零 MAC 作为 `al_mac`，缺失时才回退 `rx->src_mac` | Stage Z2 |
| **`FG-ZIR-04`** | `zmesh.roam.trigger` 仅调用 `zmeshd_ir_lower_roam()` 发送 L2 帧 | `owrt_ubus` 与 `aimesh` 漫游引导分别走 HTTP `/ubus` 与 `UDP 7788` `RAST`，`lower_roam` 返回 `UNSUPPORTED` 会导致全局漫游 RPC 对三层节点静默失效 | `zmesh.roam.trigger` 先对在线节点构造 `ZMESH_ACT_STEER` 调用 `zmeshd_ir_exec_action()`，返回 `UNSUPPORTED` 时再回退 `lower_roam` + `send_l2` | Stage Z2 |
| **`FG-ZIR-05`** | `zmesh.node.action(unbind)` 仅从 `st->nodes[]` `memmove` 删除槽位 | 模块内部仍保留活跃三层会话，500ms 后 `on_tick` 调用 `host->find_or_add_node()` 会使已解绑节点瞬间“诈尸”重生 | `unbind` 删除节点前先下发 `ZMESH_ACT_UNBIND` 到所属模块关闭套接字、擦除密钥并记入解绑墓碑，且同步擦除宿主凭据表 | Stage Z2 |
| **`FG-ZIR-06`** | `zmesh.nodes.adopt` 硬编码检查 `ZMESH_MOD_CAP_ZMESH_EXT` | 在裁剪掉 `zmesh_ext` 的纯零注入固件中，调用 `adopt` 配置 `owrt_ubus` 节点 IP 与密码会被 `-32001` 直接拒绝 | `zmesh.nodes.adopt` 同时支持 `ZMESH_MOD_CAP_AGENTLESS_L3`，写入零化安全的宿主凭据槽并触发目标协议模块 `ZMESH_ACT_ADOPT` 即时纳管 | Stage Z2 |
| **`FG-ZIR-07`** | 在 `proto_owrt_ubus` 的 `on_tick` 中同步阻塞 `connect/recv` | 子路由重启或离线时 TCP `connect` 阻塞数十秒，直接冻死单线程 `zmeshd` 的 L2 `1905.1` 收发与 LuCI IPC | 全程 `O_NONBLOCK` 非阻塞状态机（`CONNECTING -> SENDING -> RECVING -> IDLE`），单次 RPC 3s 超时与指数退避 | Stage Z3 |
| **`FG-ZIR-08`** | 登录失败或会话过期后无限高频重试 `session.login` | 密码输错时会造成高频无效登录风暴；`rpcd` 重启导致 token 失效时若不区分错误码又会永久断连 | 严格区分：已认证后遇 `-32002` / `ubus_rc == 6` 自动清空 `sid` 重登 1 次；`session.login` 本身返回 `6`（密码错误）立即置 `need_re_pair=true, tx_status="auth_failed"` 并锁定等待用户更新凭据 | Stage Z3 |
| **`FG-ZIR-09`** | 通过拼接 `/bin/sh -c` 字符串远端改配置和做回滚 | 特殊字符 SSID/密码（含单引号、`$`、反斜杠）极易引发命令解析错误或安全隐患，且破坏不同固件环境 | 100% 采用结构化 JSON-RPC：`uci.set` + `uci.apply({"rollback":true,"timeout":30})` + 下次心跳 `uci.confirm({})` 实现原生 C 级 2PC 回滚；QCA `hostapd_cli` 回退亦严格传 `file.exec` `params` 数组 | Stage Z3 |
| **`FG-ZIR-10`** | 单元测试仅测 JSON 解析函数，不测真实非阻塞 HTTP/TCP Socket 状态机 | 半包读写、`Content-Length` 粘包、`EINPROGRESS` 状态迁移极易在真实 Socket 下出错，而沙箱环境可能限制 `AF_INET bind` | 模块传输层原生支持 IPv4/IPv6 与 `unix:/path` 双端点：生产走 `TCP :80` / `:7788`，测试沙箱用真实 `AF_UNIX` `O_NONBLOCK` 数字孪生服务端验证全链路半包/超时/重登/回滚 | Stage Z3/Z4 |
| **`FG-ZIR-11`** | `cfg_mnt` 12B TLV 头直接复用 IEEE 802.3 `zmesh_crc32()` | 反汇编 `aimesh-node` `0x9d90` 证实 `cfg_mnt` CRC-32 初值为 `0x00000000` 且末尾无 `^ 0xFFFFFFFF`；复用标准 `zmesh_crc32` 会导致 `Verify checksum error !!!` 100% 丢包 | 在 `zmesh_crypto` 中新增 `zmesh_crc32_raw0(seed, buf, len)`，并对 `zmesh_crc32` 与 `zmesh_crc32_raw0` 做双向交叉反证断言 | Stage Z2/Z4 |
| **`FG-ZIR-12`** | 按 `{name, id}` 解析 `.data.rel.ro` TLV 表导致所有 TLV 编号偏移 `+1` | 交叉核对 `0x435f0 (mov w0, #2)` 与 `0x447f0 (mov w0, #4)` 发现结构体实为 `{uint64_t id, const char *name}`，`REQ_KU=1, RES_KU=2, REQ_NC=3, RES_NC=4, REQ_JOIN=0x0F` | 全部 TLV 常量按机器码实证编号固化，数字孪生双向校验枚举值 | Stage Z4 |
| **`FG-ZIR-13`** | 为支持 `aimesh` 引入外部 `libopenssl` 动态库依赖 | 违反 `zmeshd` 零外部库轻量可裁剪原则，增加固件体积并引发 OpenSSL ABI 兼容风险 | 在 `zmesh_crypto.c` 内置零依赖 `AES-256-ECB`（PKCS#7）与 ~220 行 `RSA-2048`（64×32-bit 蒙哥马利模幂 + PKCS#1 v1.5 常量时间校验 + SPKI PEM 导出） | Stage Z2/Z4 |
| **`FG-ZIR-14`** | `UDP 9999` 发现报文发送任意长度短包或未设 `0x8082` 魔数 | 反汇编 `aimesh-discovery` `0x16fc` 与 `0x18a4` 证实：长度 `!= 512`、`pkt[0xF9]` 组播位为 1、SSID 含 `<`/`>` 或 `pkt[0x110..0x111] != 0x8082` 均直接丢弃 | 严格按 512B `IBOX_COMM_PKT` 构造与校验查询/响应帧，反证测试覆盖短包、错魔数与组播 MAC 拒收 | Stage Z4 |
| **`FG-ZIR-15`** | `RES_NC` 仅加密单个 `NS` 或用错会话密钥拼接顺序 | `0x44618..0x4476c` 与 `0x9838` 证实：`RES_NC` 明文为 `Inner(0x02, NC[32]) || Inner(0x03, NS[32])` 共 `88 B` 经 `AES-256-ECB(KM)` 加密为 `96 B`，会话密钥为 `SHA256(KM[32] || NC[32] || NS[32])` | 严格实现 `88 B -> 96 B` 双内层 TLV 封装与 `KM||NC||NS` 三段式 SHA-256 派生，篡改任意 1 bit 必须触发握手失败反证 | Stage Z4 |
| **`FG-ZIR-16`** | 在栈上分配 `8 KiB` HTTP 响应缓冲区或 `RSA-2048` 临时大数组 | 嵌入式 musl 线程/信号栈小，超过 `1536 B` 违反工程栈帧红线 | 会话收发缓冲区统一置于模块动态管理的节点会话槽（`calloc`/`free`），AArch64 `-fstack-usage` 实测所有新增函数 `.su <= 1536 B` | Stage Z3/Z4/Z5 |
| **`FG-ZIR-17`** | 新增组件符号被 `zmeshd_main.c` 直接引用导致无法裁剪 | 违反模块化架构隔离，关闭 `CONFIG_ZMESH_BUILTIN_*` 时出现链接未定义符号 | `zmeshd_main.c` 零引用 `owrt_ubus` / `aimesh` 符号，仅在 `zmeshd_ir_builtins.c` 受 `#ifdef ZMESH_BUILTIN_MOD_*` 保护注册，同时编译独立 `mod_owrt_ubus.so` 与 `mod_aimesh.so` | Stage Z5 |
| **`FG-ZIR-18`** | LuCI 纳管弹窗未传 `m.save(null, true)` 或在弹窗打开时发顶部通知 | 校验失败会覆盖 `#modal_overlay` 毁掉用户输入，顶部通知被遮罩挡在 `z-index: 950` 下方不可见 | 严格遵循 `luci-ui-engineering` 规范：`form.JSONMap` + `m.save(null, true)` + 内联 `errEl` + 独立 `'cbi-modal'` 类名 + 显式 `'type':'button'` + Cancel 置首 | Stage Z5 |

---

## 三、分阶段落地里程碑与验收反证门禁（`Stage Z0 .. Stage Z5`）

| 阶段 | 里程碑交付物 | 正向验收指标 | 反证验收指标（防跑偏必测） |
| :--- | :--- | :--- | :--- |
| **Stage Z0** | QWRT R26.12.20 `uhttpd-ubus`/`rpcd`/`lldpd` 与 `aimesh-*` 全指令级取证 + 临时目录清理 | 锁定全部端口、TLV 编号、CRC 初值、RSA/AES/SHA256 KDF 与 JSON 键名 | 反证拦截 `CRC32` 初值差异（`FG-ZIR-11`）与 `{id, name}` 偏移 `+1` 陷阱（`FG-ZIR-12`） |
| **Stage Z1** | 本推演与反证台账 `docs/ZERO-INJECT-PROTOCOLS-DEDUCTION.md` | 4 代 64 轮推演 + 18 项墓碑 + ABI v1 兼容契约封板 | 核验 `sizeof(struct zmesh_mod_desc)` 零膨胀（`FG-ZIR-01`） |
| **Stage Z2** | `zmesh_crypto`（`crc32_raw0` + `AES-256-ECB` + `RSA-2048`）+ `zmesh_lldp_parse` + `zmeshd` 凭据/L3 漫游/解绑生命周期 + `zmesh-ctl adopt` 增强 | 新增 `test_stage_z2_foundation` ASAN+UBSAN 全绿；原 `test_zmesh_pruned`/`test_zmesh_full` 100% 回归通过 | 反证测试：`crc32_raw0 != crc32`、RSA 密文篡改 1 bit 拒收、畸形截断 LLDP 帧不越界、第三方交换机 LLDP 零误纳管、`unbind` 后已擦除凭据 |
| **Stage Z3** | `src/modules/proto_owrt_ubus.c`（LLDP `0x88CC` 发现 + 非阻塞 HTTP/1.1 `/ubus` 状态机 + 多方言射频探测 + `uci.apply` 2PC 回滚 + `iwinfo` STA 遥测 + BTM 漫游） | 真实非阻塞 `AF_UNIX` `uhttpd-mod-ubus` 数字孪生全链路：发现 -> 登录 -> 探测 QCA/MTK 双射频 -> 同步 SSID/SAE + `uci.confirm` -> 上报 STA RSSI -> BTM 漫游引导全通 | 反证测试：HTTP 半包分片接收、密码错误置 `auth_failed` 停止重试防爆破、远端 token 过期 `-32002` 自动单次续期、含 `F8:32:E4` 的 LLDP 自动礼让、`unbind` 后 `on_tick` 零复活 |
| **Stage Z4** | `src/modules/proto_aimesh.c`（`UDP 9999` 512B 发现 + `0x88CC` `F8:32:E4` LLDP + `TCP/UDP 7788` 12B TLV + RSA-2048/AES-256-ECB 会话建链 + 配置同步 + STA 列表 + `RAST` 漫游 + `reboot`/`led`） | 真实非阻塞 QMesh/AiMesh Node 数字孪生全链路：`UDP 9999` 发现 -> `REQ_KU/RES_KU/REQ_NC/RES_NC/REP_OK/ACK_OK` -> `REQ_JOIN/RSP_JOIN` -> `REQ_GKEY/RSP_GKEY` -> `REQ_STALIST` -> `REQ_NTF` 无线同步与 `RAST` 漫游全通 | 反证测试：`UDP 9999` 短包/错魔数/组播 MAC 拒收、12B TLV CRC 篡改 1 bit 拒收、`REQ_NC` 错误 RSA 填充拒收、双协议同驻时 `F8:32:E4` LLDP 92 分压过 `owrt_ubus` 75 分 |
| **Stage Z5** | OpenWrt `Makefile`（`zmesh-mod-owrt-ubus` / `zmesh-mod-aimesh` Kconfig 与独立 `.so` 包）+ `Makefile.standalone` + `luci-app-zmesh` 纳管联动 + AArch64 交叉编译门禁 | 全裁剪矩阵（纯 OEM / 仅内建部分 + 动态加载 `.so` / 全量 7 模块）ASAN+UBSAN 全绿；AArch64 `zmeshd` + 7 个 `mod_*.so` 零警告编译且所有 `.su <= 1536 B`；`package/zmesh-agent` `6/6` 回归全绿 | 反证测试：裁剪构建下未选模块符号零残留；LuCI JS `node --check` 语法与模态框合规扫描 0 违规；`git status` 确认 Slot A/B/C/D/Z 零触碰 |
