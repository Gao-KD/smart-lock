# SL-GW-A 校园蓝牙网关工程样板

目标是把已联调的 nRF52840 DK + W5500 收到一块双层载板上。裸板 **57.15 × 35.56 mm**，尺寸不含外壳、RJ45 伸出量、线缆弯曲空间和外置分离器。当前阶段是工程验证（EVT），尚未制板、装配、烧录或订购物料。

## 工程和试制件

按[嘉立创社区文章](https://oshwhub.com/article/article_lbarnkya)的 CLI 连接路线，在本机嘉立创 EDA 专业版 4.1.140 中创建，参见[官方 CLI 指南](https://prodocs.lceda.cn/cn/api/guide/cli.html)。

- 用专业版打开 [SL-GW-A.eprj3](SL-GW-A/SL-GW-A.eprj3)，保留整个目录。内含 [原理图](SL-GW-A/sch/Schematic1/P1.esch2) 和 [双层 PCB](SL-GW-A/pcb/PCB1.epcb2)。本机 Documents 下的同名原工程与仓库快照独立，改图后需重新导出。
- [Gerber 和钻孔](evt/SL-GW-A-EVT.zip)、[物料表](evt/BOM.csv)、[坐标表](evt/Placement.csv) 由 EDA 导出。两份表为 UTF-16、制表符分隔。共 17 个器件，应先确认 U2 插装方向、模块高度、贴装方式与排针型号。
- [PCB 检查记录](evt/drc.json) 显示 0 项违规。原理图有 1 类 ATTRMATCHCODE 警告，涉及 J1–J5 的 C124375。下单前按实物复核 2.54 mm 单排两针的引脚长度、孔径、编号和替代料。此版用排针方便测量，没有防反插和固定孔。
- 在仓库根目录执行 `python3 hardware/gateway/check.py`，按 [预期网络](pins.json) 核对 PCB 的 88 个焊盘（58 个有网络、30 个悬空）、BOM 和坐标位号、压缩包 CRC。修改版图后另需重新铺铜、执行 EDA 的 ERC/DRC 和工厂 DFM。检查脚本不判断电气选型、天线性能及装配干涉。
- [应用 HEX](evt/smartlock_gw_sl-gw-a.hex) 只适用 SL-GW-A。先单独烧录 S140 7.2.0，之后烧应用，再逐台写号。每台分配唯一 EUI、BLE 地址、MAC 和密钥，量产工具见[写号流程](../../docs/manufacturing.md)。

## PoE 够不够

**仅网关使用标准 802.3af 足够。** 按 [Cisco 的 PoE 功率表](https://www.cisco.com/c/en/us/products/collateral/networking/industrial-switches/poe-ind-data-control-single-cable-so.pdf#page=5)，Type 1 供电端上限 15.4 W，受电端按 12.95 W 预算。应确认交换机端口支持标准 PoE、整机总功率和分离器声明的功率等级。交换机可能按等级预留功率，不能只用整机功率除以网关平均功耗。

| 负载或环节 | 估算依据 |
| --- | --- |
| WIZ850io | [WIZnet 模块资料](https://docs.wiznet.io/Product/ioModule/WIZ850io) 给出的 3.3 V、100M 发送最大电流 141 mA |
| E73-2G4M08S1C | [亿佰特模块资料](https://www.ebyte.com/product/444.html) 的 +8 dBm 仅发射典型电流约 17 mA，不能当作整机峰值 |
| 处理器、无线、以太网和 LED 合计 | 按 250 mA 做首版设计估算。线性稳压后，5 V 输入约 1.25 W，U3 热耗约 0.43 W |
| 分离器 | 假定效率 75%，网线侧约 1.67 W。建议用隔离型、主动协商、稳压 5 V、输出至少 0.5 A 的成品，实测启动浪涌、轻载保持和满载温升 |

以上均为估算。门锁电机、读卡器、指纹和人脸模组不从网关取电。它们的耗电另算。普通非 PoE 交换机可配独立合规的 5 V 直流电源。

```text
标准 PoE 交换机 ── 网线 ── 802.3af 隔离分离器 ┬─ 分离后的以太网 ── U2 RJ45
                                               └─ 5 V / GND ───── J1
```

**A 版没有板载 PoE 受电电路。** 不能向 J1 输入 48 V、被动 PoE 或市电，不能靠 U2 的 RJ45 直接取电。调试前先断电测极性和短路。台架独立 5 V 与分离器只选一路。量产如果要做到单网线进盒，建议重新布局 B 版，将 PoE 磁性器件、PD 控制、输入保护、隔离 DC/DC、低压稳压和浪涌防护一起设计验证。若接受外置分离器，也需要按外壳、固定、接口防呆、ESD、温升和生产测试修改 A 版。无需重新设计 Nordic 的裸芯片射频部分，可以继续使用模组。

## 接线和固件

| 接口 | 1 脚 | 2 脚 | 用途 |
| --- | --- | --- | --- |
| J1 | 5V | GND | 唯一工作电源输入 |
| J2 | SWDIO | SWCLK | 调试器 |
| J3 | 3V3 | GND | 调试参考电压和共地，勿同时反向供电 |
| J4 | TX | RX | 3.3 V UART，交叉连接，115200 8N1，共用 J3 的地 |
| J5 | RESET | GND | 复位 |

U1 使用 E73-2G4M08S1C（C356849），U2 使用 WIZ850io（C134462），U3 使用 AP2112K-3.3（C51118）。U1 的 VDD 和 VDDH 同接 3V3。U2 在 EDA 库中第 1–6 脚对应模块 J1 的 1–6，第 7–12 脚对应模块 J2 的 6–1。装配前用实物核实方向。

| 信号 | Nordic | U1 | U2 |
| --- | --- | --- | --- |
| MOSI | P0.20 | 32 | 3 |
| SCK | P0.22 | 34 | 4 |
| MISO | P1.00 | 36 | 7 |
| CS_N | P0.24 | 35 | 5 |
| RST_N | P1.02 | 38 | 8 |
| 网络指示，低有效 | P0.13 | 33 | LED1 |

网口使用轮询，INTn 悬空。[固件引脚](../../firmware/gateway/port/nrf52/board_nrf52.h) 与 DK 有差异。A 版使用校准的内部低频 RC，只有一个网络指示灯。W5500 硬复位低电平至少 0.5 ms，释放后至少等待 50 ms，按 [WIZnet 时序要求](https://docs.wiznet.io/Product/ioModule/WIZ850io) 用示波器复核。

```sh
make -C firmware/gateway/port/nrf52 BOARD=sl-gw-a \
  SDK="$HOME/nRF5_SDK_17.1.1_8173c8a" IOLIB="$HOME/ioLibrary_Driver" -j4
```

台架继续使用 `BOARD=pca10056`，接线及串口命令见 [DK 文档](../../docs/gateway/nrf52840-dk.md)。两种目标均完成了编译，SDK 仍有 NRFX 宏重定义和链接区间相关数组边界警告。量产前复核工具链、[S140 维护状态](https://www.nordicsemi.com/Products/Development-software/S140/Download)、固件签名和可回滚升级路径。

## 从打样到批量

1. 核对 E73 天线禁布区、模组封装、跳线极性、RJ45 对板边位置和外壳开孔。确认物料可采购和人工插装顺序，再少量打样。
2. 限流供电先验 3V3、纹波及稳压器温升，读取 SWD 和 UART，再看 W5500 VERSIONR、DHCP、内网 NTP、MQTT 和掉电重连。分离器与实际型号交换机配对，测试长线、低流量不断电、交换机重启和整箱同时冷启动。
3. [S140](https://docs.nordicsemi.com/r/bundle/sds_s140/page/sds/s1xx/s140.html) 当前目标为 20 条连接。固件名单 30 条包含备用，不能同时服务 30 把。两台互备从每台主带 10 把开始，三台以上且能把故障负载均分给两个邻居时可试 13 把主锁加 7 把接管。逐台拔网线，验证每台幸存网关的主锁数加接管数不超过 20，并实测金属门关闭、上下课高峰和手机同时操作。
4. 首批进校前完成外壳固定、防反接、过流和静电保护、整机温升及无线测试，记录每台设备的出厂测试结果。按现场覆盖和总装成本决定是否集成 W5500、板载 PD 及电源。保留 SWD、量产测试点和追溯标签。
