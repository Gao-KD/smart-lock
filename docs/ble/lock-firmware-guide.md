# 门锁嵌入式固件开发指南（纯蓝牙版）

> 给门锁固件工程师的独立文档：门锁和蓝牙网关、手机之间的全部空口协议，以及怎样用现成参考代码少走弯路。网关（nRF52832 + W5500）由我们开发，门锁只需按本文实现即可接上。
>
> 版本：协议 v1（广播版本号 1，SLP 帧版本 0）。更完整的系统设计见 [protocol.md](protocol.md)，本文可单独转发。

目录

1. [两条开发路线](#1-两条开发路线)
2. [门锁需要的芯片能力](#2-门锁需要的芯片能力)
3. [身份与密钥](#3-身份与密钥)
4. [GATT 服务](#4-gatt-服务)
5. [广播](#5-广播)
6. [SLP 帧格式](#6-slp-帧格式)
7. [加密算法](#7-加密算法)
8. [连接、认证与重连](#8-连接认证与重连)
9. [数据传输与确认](#9-数据传输与确认)
10. [应用层消息（端到端）](#10-应用层消息端到端)
11. [组播](#11-组播)
12. [网关绑定 CFG_BLE_GW](#12-网关绑定-cfg_ble_gw)
13. [手机蓝牙钥匙](#13-手机蓝牙钥匙)
14. [时序参数一览](#14-时序参数一览)
15. [测试向量](#15-测试向量)
16. [联调与验收](#16-联调与验收)
17. [参考代码位置](#17-参考代码位置)
18. [常见坑](#18-常见坑)

---

## 1. 两条开发路线

| 路线 | 做法 | 工作量 | 建议 |
| --- | --- | --- | --- |
| **A. 复用参考实现（推荐）** | 仓库里的门锁固件逻辑是可移植 C99（无动态内存、无 OS 依赖），已在 PC 上有 200 多项单元测试和 160 把虚拟锁的端到端模拟。只需实现硬件抽象层 `hal.h` 和 BLE 适配 `ble_node_ops_t`。EFR32FG28 的适配已经写好（`firmware/lock/port/efr32/`）。 | 硬件驱动 + 适配层 | 用 EFR32 就直接在 Simplicity Studio 里编；换芯片只重写 port 目录 |
| B. 按本文从零实现 | 第 4–13 节是完整的线上格式，第 15 节的测试向量逐字节校验 | 大 | 只有在必须用别的语言/RTOS 时才这样做 |

不管走哪条路，**第 15 节的测试向量必须全部通过**，联调前先在单元测试里跑一遍。

门锁的本地开门（卡、密码、指纹、手机蓝牙钥匙）全部在锁内校验，不经过网关；蓝牙链路只负责平台指令下行和记录上行。

## 2. 门锁需要的芯片能力

| 能力 | 要求 | 说明 |
| --- | --- | --- |
| BLE | 5.0 及以上，外设角色 | 1M PHY；Coded PHY 作为信号差房间的后备（暂不用） |
| 并发连接 | **2 条外设连接** | 网关常连接 + 手机临时连接，同时在线 |
| 白名单 | Filter Accept List，≥ 2 个地址，运行中可改 | 平时只允许绑定的网关连接 |
| ATT MTU | ≥ 131（建议 247），支持 DLE 251 | 一个 SLP 帧 ≤ 127 字节，一个 GATT 值装下，不分片 |
| AES-128 | 硬件加速（ECB 即可，CCM 可软件实现） | 每帧一次 CCM，每条应用消息一次 CCM |
| 非易失存储 | 原子写（如 NVM3、FDS） | 帧计数器上界、网关绑定、凭证库、记录日志 |
| 低频时钟 | 32.768 kHz 晶振，≤ 50 ppm | 外设延迟 9 下每 1 s 醒一次，时钟误差大会丢连接事件 |
| 随机数 | 硬件 TRNG | AUTH 挑战 8 字节、手机挑战 8 字节 |
| 时钟 | 软件 RTC，由网关校时 | 网关每次 AUTH_RSP / ACK 都带 Unix 秒 |

参考选型：EFR32FG28（项目当前门锁主板），同类如 EFR32BG22/BG24、nRF52832/52833 也能满足。

## 3. 身份与密钥

| 名称 | 长度 | 谁持有 | 用途 |
| --- | --- | --- | --- |
| EUI | 8 字节 | 每把锁唯一 | 门锁地址；各种 nonce 的前 8 字节 |
| K_link | 16 字节 | 锁 + 平台（平台包装后下发给网关） | 锁 ↔ 网关的链路加密（MIC 4）、广播 MAC、AUTH |
| K_app | 16 字节 | 锁 + 平台 | 平台 ↔ 锁端到端加密（MIC 8），网关看不到明文；手机钥匙派生 |
| K_grp_link / K_grp_app | 16 字节 × 每台绑定网关 | 锁 + 平台 | 组播（紧急开门等），见第 11 节 |

- 密钥在出厂/安装时写入，流程见 [provisioning.md](../provisioning.md)。量产时放在芯片安全区（EFR32 Secure Vault），调试口锁死。
- **联调用演示密钥**：项目自带的演示平台把所有密钥从一个主密钥派生，方便台架测试（量产绝不能这样用）：

  ```
  K = AES-128-ECB(master = ASCII "smartlock-sim-01", 输入 16 字节 = tag | 00×7 | EUI 大端 8 字节)
  tag: 'L'(0x4C) K_link   'A'(0x41) K_app   'G'(0x47) K_grp_link   'g'(0x67) K_grp_app（后两者用网关 EUI）
  演示 EUI：锁 0x5A00_0000_00BB_FFRR（B 楼栋、FF 楼层、RR 房间），网关 0x6A00_0000_0000_BBNN
  ```

  例如楼栋 1、1 层、1 号房的锁 EUI = `0x5A00000000010101`，它的主网关是 `gw-1-1`（EUI `0x6A00000000000101`）。参考实现 `firmware/lock/port/sim/sim_net.c:sim_derive_key`。

## 4. GATT 服务

门锁是 GATT Server（外设），网关和手机是 GATT Client（中心）。

| 项 | UUID | 属性 | 方向 |
| --- | --- | --- | --- |
| 服务 | `5a1b0001-8f2c-4b6e-9d3a-6c0e5b7a1f00` | Primary Service | |
| RX | `5a1b0002-8f2c-4b6e-9d3a-6c0e5b7a1f00` | Write Without Response | 网关 → 锁 |
| TX | `5a1b0003-8f2c-4b6e-9d3a-6c0e5b7a1f00` | Notify（带 CCCD） | 锁 → 网关 |
| PHONE_RX | `5a1b0004-8f2c-4b6e-9d3a-6c0e5b7a1f00` | Write Without Response | 手机 → 锁 |
| PHONE_TX | `5a1b0005-8f2c-4b6e-9d3a-6c0e5b7a1f00` | Notify（带 CCCD） | 锁 → 手机 |

- 128 位 UUID 在空口上是小端：服务 UUID 字节序为 `00 1f 7a 5b 0e 6c 3a 9d 6e 4b 2c 8f 01 00 1b 5a`。
- **一个 GATT 值 = 一个完整 SLP 帧**（第 6 节），不分片、不拼包。
- 不用 BLE 配对/绑定（Just Works 无防中间人能力）。安全全部由 SLP 层负责：RX 上收到的任何不能通过 MIC 校验的数据直接丢弃。
- 不用 Write With Response / Indication：可靠性靠 SLP 的 ACK + 重发。
- 写入 RX 的数据只接受来自“当前网关连接”的；PHONE_RX 只接受来自“当前手机连接”的。
- **网关的连接流程**：连接 → MTU 交换（131）→ 发现服务和特征值（网关会缓存句柄）→ 写 TX 的 CCCD = 0x0001 开通知 → 锁才能发通知。锁在连接建立时就会生成 AUTH_REQ，**必须先缓存，等 CCCD 打开后再发**（参考 `port/efr32/app_ble.c` 的 `tx_hold`）。手机连接同理（CHALLENGE 等 PHONE_TX 的 CCCD 打开后发）。

## 5. 广播

锁和网关断开时发**可连接非定向广播 ADV_IND**，载荷 25 字节：

```
02 01 06                         AD Flags: LE General Discoverable, BR/EDR Not Supported
15 FF                            Manufacturer Specific Data，AD 长度 0x15 = 21
   FF FF                         company id（0xFFFF 为测试 id，量产前向 Bluetooth SIG 申请后替换）
   01                            广播格式版本
   xx                            flags（见下表）
   e0 … e7                       锁 EUI，8 字节小端
   c0 c1 c2 c3                   计数器 u32 小端（取自链路发送帧计数器，永不重复、只增不减）
   m0 m1 m2 m3                   MAC = app_mac(K_link, EUI, "ADV" | 01 | flags | EUI(小端 8) | ctr(小端 4)) 的前 4 字节
```

`app_mac` 的定义见 7.4。网关验证 MAC 和计数器单调后才会连接，伪造或回放的广播被忽略。

| flag | 值 | 含义 |
| --- | --- | --- |
| ANY | `0x01` | 允许备网关来连（主网关专属窗口已过） |
| ALARM | `0x02` | 有告警等待上报，网关优先连 |
| LOW_BATT | `0x04` | 低电量，网关自动放宽 ACK 超时 |
| RETURN | `0x08` | 锁主动离开备网关，等主网关回连 |
| UNBOUND | `0x10` | 出厂未绑定，等安装 App |
| PHONE | `0x20` | 有人碰了键盘，30 s 内手机可连 |

**广播间隔**：断开后前 30 s 用 100 ms，30 s–5 min 用 1 s，之后 2 s；低电量 5 s。手机窗口内 200 ms。

**白名单策略**：

| 状态 | 允许连接的地址 |
| --- | --- |
| 上电/新绑定后 10 s 内 | 只有主网关 |
| 断线后 60 s 内 | 只有主网关（flags 不带 ANY） |
| 之后 | 主 + 备网关（flags 带 ANY） |
| 在备网关上连续 30 min 无业务 | 锁主动断开，flags 带 RETURN，10 s 内只允许主网关 |
| 手机窗口（键盘被触碰后 30 s） | 不设白名单，任何设备可连；陌生设备只能走手机流程（第 13 节） |

只绑定了一台网关时不设专属窗口。白名单里的网关 BLE 地址来自绑定表（第 12 节）。

## 6. SLP 帧格式

所有多字节字段**小端**（nonce 例外，见第 7 节）。

```
FCF(2) SEQ(1) PAN(2) [DST(0/2/8)] [SRC(0/2/8)] FC(4) KEYID(1) PAYLOAD(n) MIC(4) CRC16(2)
└──────────────────── 头部 = CCM 的 AAD ──────────┘└─ 密文 ─┘
```

| 字段 | 说明 |
| --- | --- |
| FCF bit 2:0 | 帧类型：2 = DATA，3 = ACK，4 = MAC_CMD |
| FCF bit 3 | 加密使能，蓝牙上**恒为 1** |
| FCF bit 4 | frame pending（蓝牙上不用，置 0） |
| FCF bit 5 | ACK 请求 |
| FCF bit 9:8 | 目的地址模式：0 无、2 短地址、3 长地址 |
| FCF bit 11:10 | 源地址模式，蓝牙上恒为 0 |
| FCF bit 13:12 | 协议版本 0 |
| SEQ | 发送方自增序号（u8 回绕）；ACK 回显被确认帧的 SEQ |
| PAN | 蓝牙恒为 `0xB1E5`（与 433 MHz 版区分，防跨介质重放） |
| DST | 单播：无（模式 0）；组播：短地址 `0xFFFF`（全体）或组号 |
| FC | 帧计数器 u32，每个发送方严格递增 |
| KEYID | 1 = K_link（单播），3 = K_grp（组播） |
| MIC | 链路 MIC 4 字节 |
| CRC16 | CRC-16/CCITT-FALSE（多项式 0x1021，初值 0xFFFF，不反转，无异或输出），覆盖 FCF 到 MIC 的全部字节，小端存放 |

整帧长度 ≤ 127 字节。单播帧头 10 字节 + MIC 4 + CRC 2，所以载荷明文最多 111 字节。

| 帧 | dst_mode / dst | src_mode | 密钥 | nonce 里的 EUI |
| --- | --- | --- | --- | --- |
| 网关 → 锁 单播 | 0 | 0 | 这把锁的 K_link | **网关 EUI** |
| 锁 → 网关 单播 | 0 | 0 | 这把锁的 K_link | **锁 EUI** |
| 网关 → 锁 组播 | 2 / `0xFFFF` 或组号 | 0 | 该网关的 K_grp_link | 网关 EUI |

**帧计数器规则（锁侧）**：

- 发送：持久化“已预留上界”，每次预留一个块（参考实现 256 个）再发；重启后从上界继续，**永远不重复**。用尽（2³²）前必须换密钥。参考 `slp_txctr_take`。
- 接收：**每台网关一套**防重放窗口（主、备各一，组播各一），只接受严格大于上次的计数器；**先验 MIC，后更新窗口**。窗口只在上电或该槽位换了网关时清零。

## 7. 加密算法

### 7.1 AES-CCM*

标准 AES-128-CCM（RFC 3610），长度字段 L = 2，nonce 13 字节，MIC 长度 M = 4 或 8，明文为空时只算 MIC。

### 7.2 nonce（13 字节，**大端**）

```
nonce = EUI(8 字节大端) | 计数器(4 字节大端) | 安全级别(1 字节)
```

| 用途 | EUI | 计数器 | 级别 | MIC |
| --- | --- | --- | --- | --- |
| 链路帧（单播/组播） | 发送方 EUI | 帧计数器 FC | `0x05` | 4 |
| 应用下行（平台 → 锁） | 锁 EUI（组播：网关 EUI） | MSG_ID | `0x06` | 8 |
| 应用上行（锁 → 平台） | 锁 EUI | UPSEQ | `0x46` | 8 |
| app_mac（本地 MAC） | 见 7.4 | `0xFFFFFFFF` | `0x26` | 8 |

### 7.3 链路帧加解密

- AAD = 帧头（FCF 到 KEYID，含地址字段）。
- 明文 = MAC 命令 / ACK 载荷 / 应用密文；输出密文 + MIC4，再算 CRC16。
- 收帧顺序：CRC → 解析头部 → PAN = 0xB1E5、加密位 = 1、地址模式符合上表 → CCM 解密验 MIC → 防重放窗口 → 处理。任一步失败静默丢弃。

### 7.4 app_mac

```
app_mac(K, EUI, msg) = AES-CCM(K, nonce = EUI 大端 | FF FF FF FF | 0x26, AAD = msg, 明文为空, M = 8) 的 8 字节 MIC
```

用于广播 MAC（取前 4 字节）、手机钥匙派生与证明。

## 8. 连接、认证与重连

### 8.1 状态机

```
            有绑定                           白名单内的网关连上来
 UNBOUND ─────────▶ ADV ─────────────────────────────────────────▶ CONNECTED
    ▲               ▲ │ 到点：调广播间隔 / 置 ANY                     │ 发 AUTH_REQ（等 CCCD 打开）
    │ 绑定被清空    │ ▼                                               │ 收到正确 AUTH_RSP
    │         断开 / 认证超时 2 s / RELEASE / 回主网关                  ▼
    └──────────────────◀────────────────────────────────────────── READY
```

### 8.2 MAC 命令（MAC_CMD 帧载荷，第 1 字节为 ID，K_link 加密）

| ID | 名称 | 方向 | 载荷（含 ID） | 说明 |
| --- | --- | --- | --- | --- |
| `0x10` | AUTH_REQ | 锁 → 网关 | `10 | challenge[8] | reason u8 | batt_level u8 | flags u8`，12 字节 | challenge 用 TRNG；reason 0 = 上电后首次，1 = 重连；batt_level 0 正常 1 低 2 严重；flags 同广播 |
| `0x11` | AUTH_RSP | 网关 → 锁 | `11 | challenge[8] | unix u32 | role u8`，14 字节 | 回显挑战；unix 小端，锁据此校时；role 1 = 主，2 = 备 |
| `0x12` | RELEASE | 网关 → 锁 | `12`，1 字节 | 网关要求锁断开并优先回主网关 |
| `0x13` | LINK_Q | 锁 → 网关 | `13 | rssi i8 | disconnects u16 | auth_fail u16` | 可选，预留 |

AUTH_REQ / AUTH_RSP 的 MAC_CMD 帧都不置 ACK 请求。

### 8.3 认证流程

1. 网关连上（地址在白名单里），完成 MTU 交换、发现、打开 TX 通知。
2. 锁发 AUTH_REQ（连接建立即生成，CCCD 打开后发出）。
3. 网关验证后回 AUTH_RSP。锁检查：MIC 正确、帧计数器通过窗口、challenge 与自己发的一致 → 进入 READY，用 unix 校时。
4. **连接建立后 2 s 内没收到合法 AUTH_RSP，锁主动断开**并记 `auth_fail`（网关侧 3 s）。
5. 进入 READY 后：
   - 锁请求连接参数：间隔 100 ms、外设延迟 9（低电量 29）、监督超时 6 s（低电量 8 s）。网关会接受。
   - 锁发一条心跳（`SLP_EVT_HEARTBEAT`，HB_REASON = BOOT 或 RECONNECT），然后把锁内积压的记录按序补传。

### 8.4 断开与重连

- 监督超时、对端断开、认证失败 → 回到 ADV，按第 5 节的窗口规则广播。
- 收到 RELEASE → 断开，flags 带 RETURN，10 s 内只允许主网关。
- 在备网关上连续 30 min 没有任何业务（无下行、无上行记录）→ 同上，主动回主网关。
- 收到新绑定（第 12 节）：当前网关还在新表里就保持连接，不在就断开重新广播。

## 9. 数据传输与确认

### 9.1 网关 → 锁

- DATA 帧，**置 ACK 请求**，载荷 = 端到端密文（第 10 节）。
- 锁验完链路 MIC 立即回 ACK 帧：类型 3，SEQ = 被确认帧的 SEQ，**载荷为空**，同样 K_link 加密。
- 之后锁解开应用层、执行，再通过上行发 `SLP_RSP_RESULT`（端到端加密，回显 MSG_ID）。
- 网关每把锁同时只有一条在途指令；1.5 s（低电量 3.5 s）收不到 ACK 就重发（新帧计数器，同一 MSG_ID），最多 5 次。所以**锁必须按 MSG_ID 去重**：重复的指令不再执行，但照常回 ACK，并回 RESULT = DUPLICATE(2)（平台把它当成功；参考实现缓存最近 16 个 MSG_ID）。

### 9.2 锁 → 网关

- 结果、开门记录、告警、心跳都走锁内可靠上行队列：DATA 帧，**置 ACK 请求**。
- 网关回 ACK：SEQ 回显，**载荷 = unix u32 小端**（锁每收到一次就校时）。
- 同一时刻只有一条在途；没收到 ACK 按 300 ms、600 ms、1.2 s … 退避重发，最多 6 次后丢弃这一条（记录不会真丢：它还在锁内日志里，平台按 LOG_SEQ 发现缺口后用 READ_LOG 拉取）。
- 断线时在途标志清零，重连后从队头重发。
- 队列容量参考实现 16 条，每条应用消息 ≤ 96 字节。

## 10. 应用层消息（端到端）

网关对这一层只做透明转发。

### 10.1 格式

```
下行明文：CMD(1) | MSG_ID(4) | EXPIRES_AT(4) | TLV…
下行密文：CMD | MSG_ID | EXPIRES_AT | ENC(TLV…) | MIC(8)      AAD = 前 9 字节，nonce = 锁EUI | MSG_ID | 0x06
上行密文：UPSEQ(4) | CMD | MSG_ID | EXPIRES_AT | ENC(TLV…) | MIC(8)   AAD = 前 13 字节，nonce = 锁EUI | UPSEQ | 0x46
TLV：TYPE(1) LEN(1) VALUE(LEN)，整数小端
```

- EXPIRES_AT 为 Unix 秒，0 表示不过期；锁时间已校准且当前时间超过它时，回 RESULT = EXPIRED 不执行。
- **UPSEQ** 是锁的上行计数器，严格递增、永不重复（参考实现从链路计数器上界续起，随之持久化）。平台拒绝重复的 UPSEQ。
- 上行 RESULT 的 MSG_ID 回显下行指令；事件类上行的 MSG_ID 可为 0 或本地递增，EXPIRES_AT 为 0。

### 10.2 指令（下行）

| CMD | 名称 | 主要 TLV | 锁的动作 |
| --- | --- | --- | --- |
| `0x01` | UNLOCK 远程开门 | DURATION_S(可选) | 开门，回 RESULT |
| `0x02` | LOCKDOWN 冻结 | | 拒绝所有用户凭证（宿管 ADMIN 凭证除外） |
| `0x03` | RELEASE 解除冻结/紧急 | | |
| `0x04` | EMERGENCY 紧急常开 | | 常开直到 RELEASE（一般经组播下发） |
| `0x10` | CRED_ADD 添加凭证 | CRED_TYPE, CRED_ID, USER_ID, VALID_FROM/TO, USES, SCHEDULE, CRED_FLAGS | |
| `0x11` | CRED_DEL 删除凭证 | CRED_TYPE, CRED_ID | |
| `0x12` | CRED_CLEAR 清空 | CRED_TYPE(可选) | |
| `0x13` | USER_DEL 删除用户全部凭证 | USER_ID | 退宿 |
| `0x14` | USER_FREEZE 冻结/解冻用户 | USER_ID, FREEZE | |
| `0x20` | READ_LOG 补读记录 | LOG_SEQ(起始), COUNT | 重发日志记录（带 REPLAYED=1） |
| `0x30` | CONFIG 配置 | 任意 CFG_* TLV，含 CFG_BLE_GW | |
| `0x31` | TIME_SYNC 校时 | UNIX_TIME | |
| `0x40` | OTA_CHUNK | | 预留 |
| `0x50` | STATUS 查询状态 | | 回 RESULT + 状态 TLV |

### 10.3 上行

| CMD | 名称 | 主要 TLV |
| --- | --- | --- |
| `0x80` | RSP_RESULT 执行结果 | RESULT（+ STATUS 时附状态 TLV） |
| `0x90` | EVT_ACCESS 开门记录 | CRED_TYPE, CRED_ID/USER_ID, RESULT, UNIX_TIME, LOG_SEQ, SOURCE |
| `0x91` | EVT_ALARM 告警 | ALARM, UNIX_TIME, LOG_SEQ |
| `0x92` | EVT_BATTERY 电量变化 | BATTERY_MV, BATT_LEVEL |
| `0x93` | EVT_HEARTBEAT 心跳 | LOCK_STATE, BATTERY_MV, BATT_LEVEL, CRED_COUNT, UNIX_TIME, FLAGS, LOG_SEQ, HB_REASON |
| `0x94` | EVT_DOOR 门磁/反锁变化 | DOOR, DOUBLE_LOCK |
| `0x95` | EVT_UNLOCK_REQ 访客按呼叫键 | REQ_ID |

心跳：每 30 min（带随机抖动），以及每次链路 READY 后一次（HB_REASON：0 周期、1 重连、2 上电）。

### 10.4 TLV 类型

| 值 | 名称 | 格式 | 值 | 名称 | 格式 |
| --- | --- | --- | --- | --- | --- |
| `0x01` | RESULT | u8 | `0x10` | FREEZE | u8 1/0 |
| `0x02` | DURATION_S | u16 | `0x11` | ALARM | u8 |
| `0x03` | CRED_TYPE | u8 | `0x12` | LOG_SEQ | u32 |
| `0x04` | CRED_ID | 字节串（卡 UID 4/7/10 字节等） | `0x13` | COUNT | u16 |
| `0x05` | VALID_FROM | u32 | `0x14` | DOOR | u8 0 关 1 开 |
| `0x06` | VALID_TO | u32 | `0x15` | DOUBLE_LOCK | u8 |
| `0x07` | UNIX_TIME | u32 | `0x16` | REQ_ID | u16 |
| `0x08` | BATTERY_MV | u16 | `0x17` | HB_REASON | u8 |
| `0x09` | USER_ID | u32 | `0x18` | SOURCE | u8 |
| `0x0A` | LOCK_STATE | u8 | `0x19` | REPLAYED | u8 |
| `0x0B` | CRED_COUNT | u16 | `0x1A` | FLAGS | u8：bit0 门开、bit1 反锁、bit2 键盘锁定、bit3 时间未校准 |
| `0x0C` | BATT_LEVEL | u8 0/1/2 | `0x40` | CFG_AUTOLOCK_S | u16 |
| `0x0D` | USES | u16（0 不限，1 一次性） | `0x41` | CFG_VOLUME | u8 0–3 |
| `0x0E` | SCHEDULE | 5 字节：星期掩码(bit0 = 周一) + 开始分钟 u16 + 结束分钟 u16 | `0x42` | CFG_REMOTE | u8 |
| `0x0F` | CRED_FLAGS | u8：bit0 胁迫、bit1 冻结、bit2 宿管 | `0x43` | CFG_WRONG_LIMIT | u8 |
| | | | `0x44` | CFG_LOCKOUT_S | u16 |
| | | | `0x45` | CFG_HEARTBEAT_S | u16 |
| | | | `0x46` | CFG_DOOR_ALARM_S | u16 |
| | | | `0x50` | CFG_BLE_GW | 15 字节，见第 12 节 |

凭证类型 CRED_TYPE：1 卡 UID、2 密码、3 指纹、4 人脸、5 手机蓝牙令牌、6 离线密码（仅记录）。

RESULT：0 OK、1 过期、2 重复、3 拒绝、4 参数错、5 已满、6 硬件故障、7 未知指令、8 已反锁、9 键盘锁定中、10 用户已冻结、11 不在时段内、12 需访客请求。

ALARM：1 多次错误、2 防撬、3 胁迫、4 门未关、5 机械钥匙开门、6 电机故障。

完整定义以 `common/slp/include/slp/app.h` 为准；凭证、告警的业务规则见 [lock-features.md](../lock-features.md)。

## 11. 组播

紧急开门、全楼统一配置等由网关对连在自己身上的每把锁写**同一个**帧：

- 链路层：dst_mode = 2，dst = `0xFFFF`（全体）或组号（`0xF000` 起），KEYID = 3，密钥 = 该网关的 K_grp_link，nonce 用网关 EUI + 网关帧计数器。
- 应用层：用该网关的 K_grp_app 封装，nonce 的 EUI 用**网关 EUI**（不是锁 EUI）。
- 锁按“哪台网关发的”选对应的组播密钥和组播防重放窗口；照常回 ACK（单播 K_link）。

## 12. 网关绑定 CFG_BLE_GW

平台通过端到端加密的 CONFIG 指令下发主/备网关：

```
TLV 0x50，长度 15：gateway_eui u64 小端 | ble_addr[6] 小端 | role u8（1 主 / 2 备）
```

- 一条 CONFIG 带 1–2 个该 TLV，**整体替换**绑定表（不是追加）。
- 绑定表持久化，掉电不丢。白名单地址 = 绑定表里的 ble_addr（公共地址）。
- 换了网关的槽位，对应的防重放窗口清零。

网关这一侧的名单与每锁 K_link（用网关密钥包装）由平台另行下发给网关，锁不用关心。

## 13. 手机蓝牙钥匙

手机在 30 s 手机窗口内作为第二条连接接入，用 PHONE_RX / PHONE_TX，与网关连接同时在线：

```
手机 ── 连接，打开 PHONE_TX 通知 ───────────────────────────▶ 锁
     ◀── CHALLENGE 01 | ver(01) | EUI 8 | nonce_l 8 ─────────── 18 字节
     ── OPEN 02 | pub 9 | nonce_p 8 | proof 8 ─────────────▶   26 字节
          pub   = USER_ID u32 | VALID_TO u32 | FLAGS u8
          K_ph  = app_mac(K_app, EUI, "BK1"|pub) ‖ app_mac(K_app, EUI, "BK2"|pub)
          proof = app_mac(K_ph, EUI, "BKO"|pub|nonce_l|nonce_p)
                                         锁：现场算 K_ph（一次性易失密钥），验 proof，再按令牌规则判
     ◀── RESULT 03 | result | mac 4 ────────────────────────── 6 字节
          mac = app_mac(K_ph, EUI, "BKR"|result|nonce_l|nonce_p) 前 4 字节
锁 1 s 后断开手机；手机 10 s 内不发合法 OPEN 也断开；每次连接只接受一个 OPEN
```

nonce_l 每次连接用 TRNG 重新生成，录下的 OPEN 换一次连接就作废。成功、失败都记开门记录（凭证类型 5）。互通向量见 `common/slpgo/ble/phone_test.go` 与 `firmware/lock/tests/test_ble.c` 的 `test_phone_vector`。

## 14. 时序参数一览

| 参数 | 值 |
| --- | --- |
| 连接间隔 / 外设延迟 / 监督超时 | 100 ms / 9 / 6 s（低电量 100 ms / 29 / 8 s） |
| 锁认证超时 | 连接后 2 s |
| 网关 ACK 超时、重发 | 1.5 s（低电量 3.5 s），最多 5 次 |
| 锁上行重发 | 300 ms 起指数退避，最多 6 次 |
| 广播间隔 | 前 30 s 100 ms → 5 min 内 1 s → 之后 2 s；低电量 5 s；手机窗口 200 ms |
| 主网关专属窗口 | 断线后 60 s；上电/新绑定 10 s |
| 回主网关 | 备网关上连续 30 min 无业务；RETURN 窗口 10 s |
| 手机窗口 / 手机超时 / 结果后断开 | 30 s / 10 s / 1 s |
| 心跳 | 30 min ± 抖动 |
| 网关连接超时 | 3 s（失败后该锁 1 s 内不重试） |

常量定义：`common/slp/include/slp/ble.h`（`SLB_*`）。

## 15. 测试向量

公共参数：K_link = ASCII `"0123456789abcdef"`，K_app = ASCII `"fedcba9876543210"`，锁 EUI = `0x5A00000000010203`，网关 EUI = `0x6A00000000000101`，unix = 1764576000（`0x692D4B00`）。以下都是十六进制。C 与 Go 两边各有单元测试固化这些字节（`common/slp/tests/test_ble_vectors.c`、`common/slpgo/ble/vectors_test.go`）。

**V1 广播**（flags = ANY|ALARM，ctr = 0x01020304）

```
02010615ffffff0103030201000000005a04030201c20496d2
```

**V2 AUTH_REQ 锁 → 网关**（SEQ 1，FC 0x100，challenge 01..08，reason 0，batt 0，flags 0）

```
明文载荷 100102030405060708000000
nonce    5a000000000102030000010005
整帧     0c0001e5b100010000017df0a8eec2269a45094e0a15d2d44368def1
```

逐字段：`0c00` FCF（MAC_CMD、加密）`01` SEQ `e5b1` PAN `00010000` FC `01` KEYID `7df0…4368` 密文+MIC `def1` CRC。

**V3 AUTH_RSP 网关 → 锁**（SEQ 1，FC 0x1000，回显 challenge，unix 1764576000，role 主）

```
明文载荷 110102030405060708004b2d6901
nonce    6a000000000001010000100005
整帧     0c0001e5b100100000012981b89ca3b57c8426aa0f3be9958e41747d9356
```

**V4 远程开门下行**（MSG_ID 1001，EXPIRES_AT 1764576030，DURATION_S = 5）

```
应用明文   01e90300001e4b2d6902020500
应用密文   01e90300001e4b2d69ceb2f4bec8d6b707de6c43a5          （K_app，nonce 5a00000000010203000003e906）
DATA 整帧  2a0002e5b101100000016e4326684ab7768c1ce7586f0850709f1a9b0117ed96f51b2e0b4c
           （网关 → 锁，ACK 请求，SEQ 2，FC 0x1001）
```

**V5 锁回 ACK**（确认 V4，SEQ 2，FC 0x101，空载荷）

```
0b0002e5b10101000001da000dcafac9
```

**V6 锁上行 RESULT**（RESULT = OK，回显 MSG_ID 1001，UPSEQ 7，SEQ 3，FC 0x102，ACK 请求）

```
应用明文   80e903000000000000010100
应用密文   0700000080e9030000000000006bedda2fffcf94511539f8    （nonce 5a000000000102030000000746）
DATA 整帧  2a0003e5b1020100000132ac3d29746244d51cb388a13e07a4530637a993610532fec1e2fb0d93cd
```

**V7 网关回 ACK**（确认 V6，SEQ 3，FC 0x1002，载荷 unix 1764576001）

```
0b0003e5b102100000017404cd8a724e97d35192
```

**app_mac**：`app_mac(K_link, 0x5A00000000010203, "ADV")` = `bf5ef13ce2f6a725`

## 16. 联调与验收

### 16.1 台架环境

| 设备 | 说明 |
| --- | --- |
| 门锁主板（或开发板） | 你的固件，先用第 3 节的演示 EUI 和演示密钥 |
| 蓝牙网关 | nRF52840 DK 或 nRF52832 DK + W5500 以太网模块（我们提供固件，见 [nrf52840-dk.md](nrf52840-dk.md) / [../gateway/nrf52-w5500.md](../gateway/nrf52-w5500.md)） |
| 对照门锁（建议） | 另一块 nRF52840 DK 烧门锁原型固件（同一份门锁逻辑，按键/串口模拟刷卡和键盘），先确认网关和平台都通，再换上你的锁，见 [nrf52840-dk.md](nrf52840-dk.md) 第 6 节 |
| 电脑 | 运行演示平台（`scripts/blesim.sh` 里的 platform 进程，带 MQTT broker 和 Web 控制台） |
| 抓包（建议） | nRF52840 Dongle + nRF Sniffer for Bluetooth LE + Wireshark |

门锁要先拿到绑定（第 12 节）。台架上网关用串口命令 `sim 1 1` 扮演演示平台的 gw-1-1：EUI `0x6A00000000000101`，BLE 公共地址取 EUI 低 6 字节（`00:00:00:00:01:01`），与平台下发的 CFG_BLE_GW 一致；也可以在锁固件里把这组值写成默认绑定，跳过安装流程。

### 16.2 验收清单

| # | 项目 | 通过标准 |
| --- | --- | --- |
| 1 | 测试向量 | 第 15 节全部逐字节一致 |
| 2 | 广播 | Sniffer 看到 25 字节 ADV_IND；网关串口 `status` 的 rejected adverts 不增加 |
| 3 | 连接 + 认证 | 网关串口打印 `lock … link up (primary, boot …)`，平台控制台显示该锁在线；从连接到 READY < 1 s |
| 4 | 连接参数 | READY 后连接间隔 100 ms、延迟 9、监督 6 s（Sniffer 或网关日志） |
| 5 | 远程开门 | 控制台点“远程开门”，1.1 s 内开门并回 RESULT = OK |
| 6 | 重复指令 | 故意不回一次 ACK 让网关重发，锁只执行一次，第二次回 ACK + RESULT = DUPLICATE |
| 7 | 发卡 / 删卡 | 下发后刷卡结果正确，心跳里 CRED_COUNT 变化 |
| 8 | 开门记录 | 刷卡后 1 s 内平台收到记录，LOG_SEQ 连续 |
| 9 | 遮挡 | 屏蔽 10 s：6 s 后断开，本地开门正常，恢复后 5 s 内重连并补传记录 |
| 10 | 掉电 | 锁断电重启后帧计数器、UPSEQ 都大于掉电前（网关不报 replay） |
| 11 | 主备切换 | 主网关断电 66 s 内锁连上备网关（需要两台网关） |
| 12 | 手机钥匙 | 正确令牌开门；重放 / 错误密钥 / 过期令牌被拒 |
| 13 | 低电量 | 低电量时广播带 LOW_BATT、连接延迟 29 |
| 14 | 功耗 | 连接空闲时 BLE 平均电流 ≈ 2–4 µA（功耗分析仪实测） |

## 17. 参考代码位置

| 文件 | 内容 |
| --- | --- |
| `common/slp/`（C99） | SLP 帧编解码、CCM nonce、防重放、发送计数器、应用 TLV、端到端封装、BLE 广播/MAC 命令/手机钥匙。门锁和网关共用 |
| `common/slp/include/slp/crypto_port.h` | 加密移植接口（AES-CCM、密钥句柄），EFR32 用 PSA Crypto 实现：`firmware/lock/port/efr32/crypto_psa.c` |
| `firmware/lock/ble/ble_link.[ch]` | 门锁链路状态机（白名单角色、广播间隔、窗口、认证超时），纯逻辑，返回动作位 |
| `firmware/lock/ble/ble_node.[ch]` | 门锁 BLE 节点：认证、收发、ACK、心跳、上行队列、绑定、组播、手机钥匙。移植只需实现 `ble_node_ops_t`（发通知、广播、断开、连接参数、持久化） |
| `firmware/lock/app/lock_app.[ch]` | 门锁业务：凭证库、开门判定、告警、日志、指令执行 |
| `firmware/lock/app/lock_main_ble.[ch]` | 主循环：读卡、键盘、电池、手机窗口 |
| `firmware/lock/hal/hal.h` | 硬件抽象：电机、门磁、蜂鸣器、NVM、时间、电池 |
| `firmware/lock/port/nrf52/` | Nordic DK 门锁原型：`ble_periph.c`（SoftDevice S140/S132 外设、GATT 表、白名单广播 ↔ ble_node）、`hal_nrf52.c`（FDS、RTC、LED）。换 nRF52 系列芯片做门锁时可以直接参考 |
| `firmware/lock/port/efr32/` | EFR32FG28 适配：`app_ble.c`（蓝牙协议栈事件 ↔ ble_node）、`gatt_configuration.btconf`、`hal_efr32.c`、`periph_efr32.c`、`board.h`（引脚） |
| `firmware/lock/drivers/` | FM17550 读卡（MFRC522 兼容）、触摸键盘 |
| `firmware/lock/tests/` | 单元测试，`ctest` 运行 |
| `firmware/lock/port/blesim/` | PC 上的虚拟门锁 + 模拟空口，用来对照真实固件行为 |

编译测试（PC）：

```sh
cmake -S . -B build -DSMARTLOCK_BUILD_TESTS=ON && cmake --build build -j && (cd build && ctest)
```

EFR32 编译检查：`SDK=<simplicity_sdk 路径> firmware/tools/efr32_check.sh`。

## 18. 常见坑

1. **AUTH_REQ 在网关打开通知之前发出就丢了**：协议栈的 notify 在 CCCD 未开时会失败，必须缓存到 CCCD 打开再发（第 4 节）。
2. **nonce 是大端，帧字段是小端**：EUI 和计数器在 nonce 里大端，在帧和广播里小端。
3. **CRC 覆盖密文和 MIC**，在加密之后计算。
4. **先验 MIC 再更新防重放窗口**，否则伪造帧能把窗口推高造成拒绝服务。
5. **防重放窗口按网关分开**：主、备网关各自的计数器互不相干，用同一个窗口会在切换后拒收。
6. **帧计数器和 UPSEQ 掉电后必须继续增长**：预留块的上界要在发出第一帧之前写进 NVM。
7. **重复的下行指令**（同一 MSG_ID）不能执行第二次，但要回 ACK 和 RESULT = DUPLICATE。
8. **ACK 必须马上回**：网关 1.5 s 就重发；锁在外设延迟期间有数据要发时应在下一个连接事件发出，不要等延迟跳过的事件。
9. **白名单在手机窗口里要临时关闭**，窗口结束恢复；不要因此断开网关连接。
10. **一个 GATT 值必须是完整的一帧**：MTU 没协商到 131 以上时不要发长帧（网关一定会协商到 131）。
11. **时间以网关为准**：AUTH_RSP 和每个 ACK 都带 Unix 秒，锁内 RTC 用它校准；时间未校准时在 FLAGS 里置 bit3，不要按 EXPIRES_AT 拒绝指令。
