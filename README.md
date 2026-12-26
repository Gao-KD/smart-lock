# smart-lock

面向学校宿舍、公租房、酒店和公寓的门锁系统。当前试点采用 Nordic 蓝牙网关、每校独立的内网 IoT 平台和同一个微信小程序。宿管系统负责人员、房间和入住期限，平台负责设备、凭证和执行回执。

## 校园 BLE 试点

| 入口 | 内容 |
| --- | --- |
| [IoT 部署与宿管对接](docs/iot.md) | 单校启动、接口、安装、维修、运维网页和验收 |
| [SL-GW-A 嘉立创工程](hardware/gateway/README.md) | nRF52840 + WIZ850io，首版使用外置标准 PoE 分离器，待实物验证 |
| [手机开门与现场维修](tools/miniprogram/ble-open/README.md) | 学生和维修人员按不同授权操作 |
| [批量名单和授权码工具](tools/iot/iotctl.py) | CSV 校验、提交名单、等待门锁确认和现场二维码 |
| [国产锁芯片移植所需协议](docs/ble/lock-protocol.md) | BLE/GATT、鉴权、CONFIG、仅手机激活、回执和复位 |

无网关房间也必须先激活。出厂体验模式允许任意卡和体验密码开门，不得直接交付。运行 `scripts/iot-e2e.sh` 可用虚拟门锁和网关跑通整个独立 IoT 平台，运行 `scripts/test-access.sh` 可用主机验证 Go 平台、微信端 JS 和 C 门锁协议。启用校内接口使用 `-iot`，下方模拟器保留调试和模拟密钥接口，只在隔离环境使用。

## 早期 433 MHz 方案和模拟指标（已停用）

以下容量、射频方案和指标仅针对原有 433 MHz 设计。

- 门锁：单芯片 EFR32FG28（Sub-GHz + BLE），标准 24×240 锁体，4 节 AA 供电
- 空口：433 MHz 私有协议，“同步唤醒”：网关不发信标、只在有数据时发射，门锁每秒在自己的时隙嗅探约 1 ms 前导码，靠加密 ACK 对齐和校时，带防假前导码耗电保护；AES-128-CCM* 两层加密——见 **[docs/radio-plan.md](docs/radio-plan.md)**
- 网关：每 6–7 层一台，Linux 主机 + 3–4 路射频协处理器，以太网或 4G 回传
- 平台：MQTT 5（TLS）+ 指令下发服务，每所学校独立私有化部署
- 时延目标：单条指令 P99 ≤ 1.5 s 到锁；单网关约 270 把锁约 2 s 全部送达；广播 1 s 内全楼送达
- 门锁功能：校园卡、密码（虚位/一次性/周期）、离线密码、手机蓝牙钥匙、成员冻结与退宿、试错冻结/胁迫/防撬/门未关等告警、室内反锁与门磁、访客呼叫确认后远程开门、参数配置、开门记录补传——见 **[docs/lock-features.md](docs/lock-features.md)**
- 出厂与绑定：未绑定时体验模式（123456/任意卡/指纹/人脸）、网关批量绑定与安装师傅蓝牙绑定、两阶段提交 + A/B 密钥槽保证断电断连不变砖、授权恢复出厂——见 **[docs/provisioning.md](docs/provisioning.md)**
- 量产与安装：同一固件批量烧录，产线写号工具经串口写入身份和密钥并生成加密导入文件和二维码标签，平台导入后师傅按设置键找锁、选房间，主备网关按信号强度自动分配并自动绑定——见 **[docs/manufacturing.md](docs/manufacturing.md)**
- 连接策略：同步唤醒（一直可达）、事件即时上报 + ACK 重发、30 分钟心跳上报电量与状态（平台不轮询）、断线探测与重连、入网退避、ACK 校时、断网本地开门——见 **[docs/connectivity.md](docs/connectivity.md)**

## 模拟演示平台（在电脑上跑整套系统）

360 把虚拟门锁（运行门锁固件的真实 C 代码）+ 模拟 433MHz 空口 + 2 台网关 + 平台 + Web 控制台，20 个功能各有一键演示：

```sh
docker compose -f deploy/sim/docker-compose.yml up --build   # 或者本机: scripts/sim.sh
# 打开 http://localhost:8080 ，另开终端:
scripts/demo.sh all                                          # Docker: docker compose -f deploy/sim/docker-compose.yml exec sim demo all
```

详细说明、功能演示清单、在线画板/仿真工具对比见 **[docs/simulator.md](docs/simulator.md)**。

## 纯蓝牙版（BLE 网关）

走廊内按实测布置网关。每台网关最多主管 13 把锁，两台互备时每台 10 把（共 20 条连接，其余留给邻居断电时接管），门锁与网关保持 BLE 常连接（锁每 1 s 听一次），白名单 + 挑战应答认证，每把锁绑定主/备两台网关（主网关断电约 66 s 后邻居接管），开门凭证在锁内本地校验。帧格式、两层加密、门锁业务逻辑、平台下发服务与 433 版共用。协议（锁↔网关、网关↔平台）见 **[docs/ble/protocol.md](docs/ble/protocol.md)**。

**给门锁开发方的完整对接协议**（连接网关、连接手机、注册绑定、下发、查询、上报、恢复出厂、OTA、产测写号、示例报文、合规测试）：**[docs/ble/lock-protocol.md](docs/ble/lock-protocol.md)**。

```sh
scripts/blesim.sh                          # 160 把虚拟锁 + 8 台蓝牙网关 + 平台，http://localhost:8080（每台 20 把，是压力测试，不是部署建议）
(cd platform && go run ./cmd/bledemo all)  # 端到端场景：连接、批量发卡、高峰、网关断电切换、单锁遮挡
```

真机台架（nRF52840 DK）：**[蓝牙网关](docs/gateway/nrf52840-dk.md)**（DK + W5500 以太网，20 条 BLE 连接；接线、编译烧录、配置、联调）和 **[门锁原型](docs/ble/dk-lock-prototype.md)**（同一块 DK 烧门锁固件，按键/串口模拟刷卡、键盘、门磁）。两块 DK 加电脑上的演示平台，就能跑通远程开门、发卡、记录上传、断网补传。旧的 nRF52 DK（nRF52832）见 [docs/gateway/nrf52-w5500.md](docs/gateway/nrf52-w5500.md)。

**量产门锁芯片待定**，计划用国产蓝牙芯片，[选型要求](docs/hardware/handoff.md#3-门锁芯片选型要求)已写明。nRF54L15 DK 门锁原型（nRF Connect SDK / Zephyr，`firmware/lock/port/ncs`）只作开发参考，见 [docs/ble/nrf54l15-lock.md](docs/ble/nrf54l15-lock.md)。

## 目录

| 目录 | 内容 | 语言 |
| --- | --- | --- |
| `common/slp` | 空口协议库：帧编解码、CRC、CCM nonce、防重放、发送计数器、消息去重、应用 TLV、时隙计算、两层加密封装；`port/host` 为 PC 用的 AES-128-CCM* 实现 | C99 |
| `common/slpgo` | 同一协议的 Go 实现（网关、平台使用，与 C 版互通测试）+ 模拟平台约定 | Go |
| `firmware/lock` | 门锁固件：锁状态机（含反锁、门磁）、凭证库（校园卡只读卡号、密码、周期/次数/冻结）、离线密码、蓝牙令牌、告警与记录日志、命令处理、锁端 MAC（ACK 同步、假唤醒防护、失联重连、上行确认重发）、硬件抽象 | C99 |
| `firmware/lock/port/nrf52` | Nordic DK 门锁原型（nRF52840 DK / nRF52 DK）：同一份门锁逻辑跑在 SoftDevice 上，按键/LED/串口模拟读卡、键盘、电机，台架联调网关用，见 [dk-lock-prototype.md](docs/ble/dk-lock-prototype.md) | C |
| `firmware/lock/port/ncs` | nRF54L15 DK 门锁原型（nRF Connect SDK / Zephyr）：同一份门锁逻辑跑在 Zephyr 蓝牙主机 + SoftDevice Controller 上，见 [nrf54l15-lock.md](docs/ble/nrf54l15-lock.md) | C |
| `firmware/lock/port/efr32` | EFR32FG28 移植层（对应主板已停用，留作参考）：引脚表 `board.h`、板级驱动、PSA 加密、板级自检程序（射频/蓝牙/模组驱动待实现，见该目录 README） | C |
| `firmware/lock/port/sim` | 模拟平台：locksim（数百把虚拟锁 + 模拟空口 + 模拟射频协处理器） | C |
| `firmware/rcp` | 网关射频协处理器固件（待实现） | C |
| `gateway` | 网关主机程序：入网、锁表与信道/时隙分配、按周期的优先级调度、周期内插入紧急指令、链路层加密与防重放、上行 ACK、MQTT 桥接 | Go |
| `platform` | 私有化平台：指令下发服务（HTTP 开放接口、按网关分批、三段确认、离线补发）、上行解密与去重、记录缺口补传、离线密码/蓝牙钥匙签发、Web 控制台、功能演示程序、docker-compose 部署 | Go |
| `deploy/sim`、`scripts` | 模拟平台一键启动（Docker / 本机脚本）与功能演示 | |
| `proto/gateway/v1` | 网关与平台之间的消息定义 | Protobuf |

## 硬件

现行方案是纯蓝牙：网关用 nRF52840，量产门锁用国产蓝牙芯片，**型号未定**。

- **[硬件交付说明](docs/hardware/handoff.md)**：硬件工程师先看这篇。现在能做什么、芯片选型要求、分工和验收
- [门锁主板和前面板规格](docs/hardware/board-spec.md)：电源、信号清单、各部分电路；主控和引脚留空
- [门锁原理图和 PCB 指南](docs/hardware/pcb-guide.md)、[采购清单](docs/hardware/purchase-list.md)
- [网关板 SL-GW-A](hardware/gateway/README.md)：嘉立创 EDA 工程，待打样验证
- [旧 EFR32FG28 + 433 MHz 主板](hardware/archive/mainboard-efr32-433/README.md)：**已停用，不要照着打样**

## 构建与测试

```sh
# 协议库 + 门锁固件逻辑（主机上编译，用模拟硬件跑单元测试）
cmake -S . -B build && cmake --build build -j && ctest --test-dir build --output-on-failure
./build/firmware/lock_host_demo

# Go：协议库、网关、平台的单元测试
(cd common/slpgo && go test ./...) && (cd gateway && go test ./...) && (cd platform && go test ./...)

# 只看网关调度（不需要 MQTT 和门锁）
cd gateway && go run ./cmd/gateway -dry-run -locks 270 -channels 3

# 整套系统：见上面“模拟演示平台”
```

## 现状

协议格式、锁状态机、全部门锁功能（见 [lock-features.md](docs/lock-features.md)）、连接策略（见 [connectivity.md](docs/connectivity.md)）、两层加密、网关调度与 MQTT 桥接、平台下发与上行处理已实现并有测试，并能在模拟平台上端到端运行。以下尚未实现：

- EFR32 移植：板级驱动（GPIO、ADC、电机、NVM3、开关输入）和 PSA 加密已写好但只过了语法检查，未在 Simplicity SDK 中编译、未上板；RAIL 收发、BLE 协议栈与蓝牙钥匙挑战应答、FM17550/键盘/指纹/人脸驱动、主循环、OTA 待实现
- 网关射频协处理器串口驱动、持久化队列、入网 K_dev 校验（模拟平台里用 UDP 代替串口）
- 平台数据库、密钥服务（KMS）、鉴权（模拟平台里用内存和模拟密钥代替）
- 指纹/人脸模组驱动、OTA、日志拉取
