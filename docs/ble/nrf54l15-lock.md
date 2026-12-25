# 纯蓝牙版门锁改用 nRF54L15：对比、DK 原型和量产板方案

Nordic 现在主推 nRF54L 系列。这篇文档回答三件事：nRF54L15 和现在用的 nRF52840 有什么区别；门锁和网关分别该不该换；如果换，开发板原型和量产主板怎么做。

- DK 原型的代码：`firmware/lock/port/ncs`（nRF Connect SDK / Zephyr，板子 nRF54L15 DK，PCA10156）
- **门锁开发板上手、接线和逐项测试**：[nrf54l15-dk-lock-bench.md](nrf54l15-dk-lock-bench.md)（采购清单、Board Configurator 设置、引脚总表、RC522 读卡和 4x3 键盘）
- 门锁逻辑、协议、平台都不改，和 nRF52 DK 原型、EFR32 主板、模拟器是同一份代码
- **2026-12 更新：量产门锁改用国产蓝牙芯片，型号未定；433 MHz 版已停用。** nRF54L15 只作为开发板参考。下文的选型结论写于这个决定之前，现行要求见[硬件交付说明](../hardware/handoff.md)

目录

1. [结论](#1-结论)
2. [nRF54L15 和 nRF52840 对比](#2-nrf54l15-和-nrf52840-对比)
3. [SDK 怎么选](#3-sdk-怎么选)
4. [nRF54L15 DK 门锁原型](#4-nrf54l15-dk-门锁原型)
5. [从 nRF5 SDK 移植到 NCS 的对照表](#5-从-nrf5-sdk-移植到-ncs-的对照表)
6. [量产主板（纯蓝牙版 rev B）方案](#6-量产主板纯蓝牙版-rev-b方案)
7. [量产固件还要做的事](#7-量产固件还要做的事)
8. [网关为什么暂时不换](#8-网关为什么暂时不换)
9. [已验证与未验证](#9-已验证与未验证)
10. [资料来源](#10-资料来源)

---

## 1. 结论

| 设备 | 建议 | 理由 |
| --- | --- | --- |
| **纯蓝牙版门锁** | **开发板用 nRF54L15，量产芯片另选** | 电池供电、和网关常连接，收包电流越低越好；KMU 能把门锁密钥锁在芯片里；去掉 433 MHz 射频件后整板略便宜 |
| 433 MHz 版门锁 | 已停用 | 现行方案是纯蓝牙 |
| **蓝牙网关** | **暂时不换，继续 nRF52840 DK + W5500** | 插电不在乎功耗；nRF54L15 官方实测 20 条连接，正好是现在网关的 20 条，没有余量；刚在 nRF52840 上跑通（PR 17–20），现在迁移只有成本没有收益 |

## 2. nRF54L15 和 nRF52840 对比

| 项 | nRF52840 | nRF54L15 |
| --- | --- | --- |
| 内核 | Cortex-M4F 64 MHz | Cortex-M33 128 MHz（带 DSP、FPU），另有 128 MHz RISC-V 协处理器（FLPR，可做软件外设） |
| 存储 | 1 MB Flash，256 KB RAM | 1.5 MB NVM（RRAM），256 KB RAM |
| 射频电流（3 V，0 dBm，1M） | 收 4.6 mA，发 4.8 mA | 收 3.4 mA，发 4.8 mA |
| 最大发射功率 | +8 dBm | +8 dBm（CSP 封装），+7 dBm（QFN 封装） |
| 接收灵敏度（1M） | -95 dBm | -96 dBm |
| 睡眠电流 | System ON + RTC 约 1.5 µA | 0.7–2.9 µA（3 V，视保留 RAM 和时钟） |
| 供电 | 1.7–5.5 V（带 VDDH 高压稳压） | 1.7–3.6 V |
| USB / QSPI | 有 / 有 | **都没有** |
| ADC | 12 位 | 10 位 2 MS/s，过采样 14 位，8 路（P1 口） |
| 安全 | CryptoCell 310 | TrustZone、抗侧信道加密引擎、KMU（密钥管理，密钥不可读出）、防拆检测（TAMPC） |
| GPIO（常用封装） | 48（aQFN73） | 31（QFN48 6×6），35（QFN52），32（CSP47） |
| 芯片价（LCSC，千片） | 更贵 | 约 2.96 美元（NRF54L15-QFAA-R） |
| 开发板 | nRF52840 DK（PCA10056） | nRF54L15 DK（PCA10156），39 美元 |
| SDK | nRF5 SDK 17.1（停止更新）或 NCS | **只有 NCS**：Zephyr 版，或 Bare Metal 版（S115/S145 SoftDevice） |
| 多连接 | S140 实测 20 条（我们网关在用） | Nordic 实测 20 条，能不能跑满看连接间隔和吞吐 |

**性能**：CPU 主频翻倍，M33 比 M4F 每兆赫也略快，所以算力是 nRF52840 的两倍多；收包电流低约 25%；射频距离两者差不多。整体上 nRF54L15 更好，代价是 GPIO 少、没有 USB、供电上限 3.6 V、只能用 NCS。

**GPIO 分三个电源域**，画板时最容易出错（来自 Nordic 的 nRF54L 引脚规划指南）：

| 端口 | 域 | 能用的外设 | 能唤醒 | 备注 |
| --- | --- | --- | --- | --- |
| P0.00–P0.04 | 低功耗域 LP | UARTE30、SPIM30、TWIM30 | 能 | 只有 5 个脚 |
| P1.00–P1.14（QFN48） | 外设域 PERI | UARTE/SPIM/TWIM 20/21/22、PWM、ADC（AIN0–7）、NFC（P1.02/03） | 能 | P1.00/01 是 32.768 kHz 晶振 |
| P2.00–P2.10 | MCU 域 | UARTE00/SPIM00（同一个实例，二选一） | **不能** | 高速 SPI 用，适合放纯输出 |

SPI 的 SCK、I²C 的 SCL 必须放在数据手册标了“时钟脚”的引脚上；外设一般只能用本域的引脚。

## 3. SDK 怎么选

nRF54L15 不能用 nRF5 SDK。NCS 有两条路：

| 路线 | 和现有代码的关系 | 优点 | 缺点 |
| --- | --- | --- | --- |
| **NCS（Zephyr）**，本 PR 用这条 | 重写端口层的 BLE（Zephyr 主机 API）和存储（settings/ZMS）；门锁逻辑不动 | Nordic 主线，资料和例程最多；MCUboot 升级、PSA 加密 + KMU、电源管理都现成；以后换 nRF54LM20 等也是同一套 | 要学 Zephyr（devicetree、Kconfig、west） |
| NCS Bare Metal（S115 SoftDevice） | `sd_ble_*` 接口和 S140 很像，`ble_periph.c` 改得最少 | 最像 nRF5 SDK，不用 RTOS | 2025 年 8 月才发布，2.0 版刚出，例程和社区资料少；FDS 换成新的 storage 库 |

选 Zephyr 的原因：门锁量产要用 MCUboot 空中升级、PSA 加密 + KMU 存密钥，Zephyr 版这些都已经是正式支持；端口层本身只有 4 个 C 文件，加构建和板级配置共约 1500 行，重写一次的成本不高。

## 4. nRF54L15 DK 门锁原型

### 4.1 准备

- nRF54L15 DK（PCA10156）一块，USB-C 线
- nRF Connect for Desktop 里装 **Board Configurator**，把 **VDD 改成 3.3 V**。DK 出厂是 1.8 V，DRV8833 输入高电平要 2 V，DFPlayer 也按 3.3 V 电平工作，1.8 V 下不可靠。只用板载按键和 LED 时不用改
- nRF Connect SDK v3.4.3（用 nRF Connect for VS Code 或 `nrfutil sdk-manager` 安装，带工具链）

### 4.2 编译、烧录

```sh
# 在 NCS 环境里（VS Code 终端，或 nrfutil sdk-manager toolchain launch --shell）
west build -b nrf54l15dk/nrf54l15/cpuapp -d build/lock54 firmware/lock/port/ncs   # 或 firmware/tools/ncs_check.sh
west flash -d build/lock54            # 第一次如果报 readback protection：west flash --recover
```

串口：DK 的 VCOM1（P1.04 TX / P1.05 RX），115200 8N1。Board Configurator 里 VCOM1 要保持打开，只关它的流控，见 [nrf54l15-dk-lock-bench.md 第 2 节](nrf54l15-dk-lock-bench.md#2-第一步board-configurator-设置必须先做)。

配置和操作命令与 nRF52 DK 原型完全一样（`sim 1 1 1`、`save`、`card`、`pin`、`door`、`status`……），见 [dk-lock-prototype.md](dk-lock-prototype.md) 第 2–4 节。

### 4.3 按键、LED、外接模块

nRF54L15 DK 的按键和 LED 从 0 开始编号（nRF52 DK 从 1 开始），功能一一对应：

| nRF54L15 DK | 引脚 | 作用 | 对应 nRF52840 DK |
| --- | --- | --- | --- |
| Button 0 | P1.13 | 刷演示卡 | Button 1 |
| Button 1 | P1.09 | 门磁开/关切换 | Button 2 |
| Button 2 | P1.08 | 触摸键盘唤醒（打开手机钥匙窗口） | Button 3 |
| Button 3 | P0.04 | 室内反锁旋钮 | Button 4 |
| LED0 | P2.09 | 离合器吸合（门能开） | LED1 |
| LED1 | P1.10 | 网关链路已认证（READY） | LED2 |
| LED2 | P2.07 | 短闪：开门成功 | LED3 |
| LED3 | P1.14 | 常亮：未绑定；长闪：拒绝/告警 | LED4 |

外接模块（可选）。完整接线、引脚总表和测试步骤见 [nrf54l15-dk-lock-bench.md](nrf54l15-dk-lock-bench.md)，这里只列要点：

| 模块 | 模块引脚 | 接 DK | 说明 |
| --- | --- | --- | --- |
| DRV8833 电机驱动 | AIN1 / AIN2 / SLP | P2.06 / P2.08 / P2.10 | 这三个是跟踪调试脚，不用跟踪时空闲；VM 接 5 V 或电池，GND 共地 |
| MC-38 门磁 | 一端 | P1.12 | 另一端接 GND；内部上拉，低 = 门关；接上并读到“关”以后接管 Button 1 |
| DFPlayer Mini | RX | P1.11（串 1 kΩ） | UARTE21 只发不收，9600 波特；VCC 接 5 V，喇叭接 SPK1/SPK2；TF 卡放 `/MP3/0001.mp3` 起的语音（`firmware/tools/make_voice.sh`） |
| RC522 读卡 | SDA / SCK / MOSI / MISO | P2.05 / P2.01 / P2.02 / P2.04 | SPIM00 4 MHz；RST 接 3.3 V，IRQ 不接（轮询）；要在 Board Configurator 关外部存储 |
| 4x3 矩阵键盘 | R1–R4 / C1–C3 | P1.06、P1.07、P2.00、P2.03 / P0.00、P0.02、P0.03 | 要关 VCOM0 和 VCOM1 流控 |

引脚定义在 `firmware/lock/port/ncs/boards/nrf54l15dk_nrf54l15_cpuapp.overlay`，改接线只改这个文件。

### 4.4 资源占用

NCS v3.4.3 编译结果（含 RC522 和键盘）：Flash 158 KB / 1524 KB（10%），RAM 87 KB / 256 KB（33%）。凭证库按 1000 条编译（和 nRF52840 DK 一样）。

## 5. 从 nRF5 SDK 移植到 NCS 的对照表

| 功能 | nRF52 DK 原型（`port/nrf52`） | nRF54L15 DK（`port/ncs`） |
| --- | --- | --- |
| 协议栈 | S140 SoftDevice，`sd_ble_*` | SoftDevice Controller + Zephyr 蓝牙主机，`bt_*` |
| GATT 服务 | `sd_ble_gatts_service_add` 运行时建表 | `BT_GATT_SERVICE_DEFINE` 静态定义，UUID、特征顺序不变（网关是发现句柄，不依赖固定句柄） |
| 事件 | SoftDevice 观察者入队，主循环处理 | 蓝牙线程回调入 `k_msgq`，主线程处理（门锁逻辑仍然只在一个线程里跑） |
| 白名单广播 | `sd_ble_gap_whitelist_set` + `FILTER_CONNREQ` | `bt_le_filter_accept_list_add` + `BT_LE_ADV_OPT_FILTER_CONN` |
| 订阅前的通知 | 收到 CCCD 写入事件后补发 | `bt_gatt_is_subscribed` 判断，CCC 变化时补发 |
| 时间 | RTC2 计数 | `k_uptime_get_32()`（GRTC） |
| 存储 | FDS 记录，等 SoftDevice 写完 | settings + ZMS（RRAM 用的存储），`settings_save_one` 返回即已落盘 |
| GPIO | `nrf_gpio_*`，引脚写在头文件 | `gpio_dt_spec`，引脚写在 devicetree overlay |
| 语音串口 | 直接写 UARTE1 寄存器 | UART 驱动 `uart_poll_out` |
| 随机数 | `sd_rand_application_vector_get` | `sys_csrand_get` |
| 主循环 | 忙轮询 | `k_sem_take` 带超时睡眠，到点或有事件才醒 |
| 复位 | `NVIC_SystemReset` | `sys_reboot` |

## 6. 量产主板（纯蓝牙版 rev B）方案

> 本节是早期设想，未画板，**不是量产选型**。量产门锁会改用国产蓝牙芯片，现行规格见 [board-spec.md](../hardware/board-spec.md)。

在 [rev A 规格](../../hardware/archive/mainboard-efr32-433/board-spec.md) 基础上把 EFR32FG28 换成 nRF54L15 QFN48（NRF54L15-QFAA），其余模块（电源、电机、NFC 读卡、键盘、指纹、门磁、开关）的参考电路不变。

### 6.1 和 rev A 的差别

| 项 | rev A（EFR32FG28） | rev B 纯蓝牙版（nRF54L15） |
| --- | --- | --- |
| 主控 | EFR32FG28B322F1024IM68 | NRF54L15-QFAA（QFN48 6×6） |
| 高频晶振 | 39 MHz | 32 MHz（按 Nordic 参考电路选型和负载电容） |
| 32.768 kHz 晶振 | 有 | 有，接 P1.00/P1.01（常连接的时间窗口靠它的精度） |
| 433 MHz 射频 | 匹配网络 + 弹簧天线 | **去掉** |
| 2.4 GHz | 匹配 + PCB 天线 | 按 Nordic QFN48 参考布局的匹配 + PCB 天线 |
| 供电 | 3V3 降压（TPS629210） | 不变；nRF54L15 上限 3.6 V，不能直接接电池 |
| 内部 DC/DC | — | 按参考电路加 DC/DC 电感，固件打开 DC/DC |
| 调试日志串口 | EUSART0（PA8/PA9） | 改用 SEGGER RTT（走 SWD，不占 GPIO） |
| FM17550 复位脚 NRSTPD | 单独 GPIO | 接 3V3_NFC（RC 延时），读卡器上电即退出复位，省一个脚 |
| 人脸版 | 同一块板选贴 | 见 6.3 |

### 6.2 引脚表（标准版：卡 + 密码 + 指纹 + 蓝牙）

QFN48 去掉 32 kHz 晶振后有 29 个可用 GPIO，标准版正好用满。原则：要唤醒的输入放 P0/P1；ADC 必须在 P1 的 AIN 脚；读卡 SPI 放 P2 的 SPIM00；不用唤醒的纯输出放 P2。

| 信号 | nRF54L15 引脚 | 外设 | 方向 | rev A 引脚 | 说明 |
| --- | --- | --- | --- | --- | --- |
| TAMPER | P0.00 | GPIO 唤醒 | 入 | PB1 | 面板防撬，System OFF 也能唤醒 |
| SETUP_KEY | P0.01 | GPIO 唤醒 | 入 | PA5 | 室内设置键，System OFF 也能唤醒 |
| KEY_INT | P0.02 | GPIO 唤醒 | 入 | PA0 | 触摸键盘中断，低有效 |
| KEY_SCL | P0.03 | TWIM30 SCL | 双向 | PA12 | 时钟脚；4.7 kΩ 上拉 |
| KEY_SDA | P0.04 | TWIM30 SDA | 双向 | PA13 | |
| MECH_KEY | P1.02 | GPIO 唤醒 | 入 | PA11 | NFC1 脚当 GPIO 用（UICR 关 NFC）；和 P1.03 空闲都上拉为高，避免两脚电平不同时漏电 |
| DBL_LOCK | P1.03 | GPIO 唤醒 | 入 | PB0 | NFC2 脚当 GPIO 用，同上 |
| VBAT_ADC | P1.04 | SAADC AIN0 | 模拟 | PB2 | 电池分压，换算同 rev A |
| MOT_ISENSE | P1.05 | SAADC AIN1 | 模拟 | PB4 | 电机电流采样，堵转判断同 rev A |
| FP_TX | P1.06 | UARTE21 TX | 出 | PD2 | 接指纹模组 RX |
| FP_RX | P1.07 | UARTE21 RX | 入 | PD3 | 接指纹模组 TX |
| NFC_IRQ | P1.08 | GPIO 唤醒 | 入 | PA4 | FM17550 低功耗寻卡发现卡 |
| DOOR_HALL | P1.09 | GPIO 唤醒（双沿） | 入 | PA7 | DRV5032，低 = 门关 |
| BUZZER | P1.10 | PWM20 | 出 | PA14 | 硬件 PWM 出 2.7 kHz（PWM 只能用 P1 脚） |
| FP_TOUCH | P1.11 | GPIO 唤醒 | 入 | PA6 | 指纹手指检测 |
| LED_R | P1.12 | GPIO | 出 | PB5 | |
| LED_G | P1.13 | GPIO | 出 | PC10 | |
| LED_B | P1.14 | GPIO | 出 | PC11 | |
| NFC_PWR_EN | P2.00 | GPIO | 出 | PC5 | 下拉，低 = 读卡器断电 |
| NFC_SCK | P2.01 | SPIM00 SCK | 出 | PC0 | 时钟脚，4 MHz 模式 0 |
| NFC_MOSI | P2.02 | SPIM00 MOSI | 出 | PC1 | |
| VBAT_EN | P2.03 | GPIO | 出 | PC9 | 下拉 |
| NFC_MISO | P2.04 | SPIM00 MISO | 入 | PC2 | |
| NFC_CS | P2.05 | GPIO | 出 | PC3 | 低有效 |
| MOT_IN1 | P2.06 | GPIO | 出 | PC6 | 和 DK 原型同一个脚 |
| FP_PWR_EN | P2.07 | GPIO | 出 | PD4 | 下拉 |
| MOT_IN2 | P2.08 | GPIO | 出 | PC7 | 和 DK 原型同一个脚 |
| KEY_BL_EN | P2.09 | GPIO | 出 | PD8 | 下拉 |
| MOT_NSLEEP | P2.10 | GPIO | 出 | PC8 | 下拉，和 DK 原型同一个脚 |
| XL1 / XL2 | P1.00 / P1.01 | 32.768 kHz 晶振 | — | PD0/PD1 | 固定 |
| SWDIO / SWDCLK / nRESET | 专用脚 | 调试、RTT 日志 | — | PA1/PA2 | 接调试口或 Tag-Connect |

去掉的 rev A 信号：VCOM_TX/RX（改 RTT）、SWV、SPARE_WAKE、NFC_NRST（接电源）、人脸相关 4 个（见 6.3）。

**画板前要核对**：SPIM00 的 SCK/MOSI/MISO 用的是 nRF54L15 DK 外部 Flash 的同一组脚，TWIM30 的 SCL 用 P0.03（Zephyr 例程用过），都是时钟脚；画原理图时仍要对照 nRF54L15 数据手册 QFN48 引脚表再确认一遍时钟脚标记。

### 6.3 人脸版

人脸版要多 4 个脚（FACE_TX、FACE_RX、FACE_PWR_EN、PROX_INT），QFN48 已经没有空脚。两个办法：

1. **推荐**：键盘的 I²C 总线上加一颗低静态电流的 I²C GPIO 扩展芯片，把 LED_R/G/B、KEY_BL_EN、FP_PWR_EN、FACE_PWR_EN 这类慢速输出挪过去，空出的 P1 脚给 FACE_TX/RX（UARTE22）和 PROX_INT。标准版不贴扩展芯片
2. 人脸版换 nRF54LM20（GPIO 多得多、RAM 512 KB），固件同一套 NCS 代码只换板级 overlay；但要多维护一个主控型号

### 6.4 成本

按项目文件 `cost/mainboard_revA_bom_cost.csv` 的千片价：EFR32FG28 约 23 元，nRF54L15 约 2.96 美元（约 21 元，LCSC 千片）；再去掉 433 MHz 匹配件和弹簧天线（约 0.7 元），39 MHz 换 32 MHz 晶振价钱相当。主控部分每板省 2–3 元。芯片价格跟渠道走，下单前再询一次价。

### 6.5 功耗预期

常连接（每 1 s 听一次）是门锁的主要射频功耗，nRF54L15 收包 3.4 mA，比 nRF52840 低约 25%，预计不会超过 [protocol.md 5.1](protocol.md#51-常连接的功耗) 里按 EFR32 估的 2–3.5 µA。具体数字必须用 PPK2 在量产板上实测，不要拿估算去报电池寿命。

## 7. 量产固件还要做的事

DK 原型为了好调试，没做下面这些。量产板需要：

1. **密钥进 KMU**：仿照 `port/efr32/crypto_psa.c` 写 PSA Crypto 版的 `slp/crypto_port.h`，K_link、K_app、组密钥作为 KMU 持久密钥，产测时写入后不可读出；去掉 `crypto_host.c`
2. **低功耗**：关串口（`CONFIG_SERIAL=n`，日志走 RTT 且量产关闭）；按键、门磁等改 GPIO 中断（P0/P1 的 sense）而不是 20 ms 轮询；外设用 device runtime PM 在空闲时关掉；打开 DC/DC；确认 32.768 kHz 晶振作为低频时钟
3. **读卡、键盘、指纹驱动**：FM17550（SPIM00）、触摸键盘（TWIM30）、指纹（UARTE21）按 rev A 的固件逻辑移植到 Zephyr 驱动接口
4. **电池和电机电流采样**：SAADC（AIN0/AIN1），堵转检测阈值沿用 `board.h` 的 `BOARD_MOT_*`
5. **空中升级**：MCUboot + 网关下发镜像；1.5 MB NVM 足够 A/B 两个槽
6. **调试口保护**：量产打开 APPROTECT，防止读出固件

## 8. 网关为什么暂时不换

- 网关插电，nRF54L15 的低功耗用不上
- 连接数是网关的瓶颈。nRF54L15 的蓝牙控制器官方实测上限 20 条，和 nRF52840 网关现在配的 20 条一样，换了也不能多带锁
- nRF54L15 没有 USB；W5500 要 3.3 V，DK 出厂 1.8 V 得先改
- 网关固件刚在 nRF52840 + nRF5 SDK 上跑通（PR 17–20），迁移要把 SoftDevice 中心角色、FDS、W5500 驱动全部重写
- 将来网关如果要升级（比如更多连接、更大缓存、USB），看 nRF54LM20（RAM 512 KB，带 USB），用的也是 NCS，可以复用本 PR 的 NCS 端口经验

## 9. 已验证与未验证

| 项 | 状态 |
| --- | --- |
| `firmware/lock/port/ncs` 在 NCS v3.4.3 + Zephyr SDK 1.0.1 下编译通过（`nrf54l15dk/nrf54l15/cpuapp`），无警告（板级自带的 `NRF_PLATFORM_LUMOS` 弃用提示除外） | 已验证 |
| 上 DK 实测：广播、网关连接认证、开门、记录上报、存储掉电保持 | **未验证**，手上没有 nRF54L15 DK |
| DFPlayer、DRV8833、门磁、RC522、4x3 键盘在 nRF54L15 DK 上的电平和时序 | 未验证（测试步骤见 [nrf54l15-dk-lock-bench.md](nrf54l15-dk-lock-bench.md)） |
| 6.2 引脚表 | 按 Nordic 引脚规划指南和 DK 设计整理，画板前要对照数据手册复核 |
| 功耗、成本数字 | 来自数据手册和分销商报价，未实测 |

## 10. 资料来源

- [nRF54L15 产品页](https://www.nordicsemi.com/Products/nRF54L15)（内核、存储、电流、封装、GPIO 数）
- [nRF54L15 DK](https://www.nordicsemi.com/Products/Development-hardware/nRF54L15-DK)、[DK 连接器与 GPIO 分配](https://docs.nordicsemi.com/r/bundle/ug_nrf54l15_dk/page/ug/nrf54l15_dk/hw_desription/connector_if.html)、[DK 供电（默认 1.8 V）](https://docs.nordicsemi.com/r/bundle/ug_nrf54l15_dk/page/ug/nrf54l15_dk/hw_desription/power_supply.html)
- [nRF54L 引脚规划指南](https://devzone.nordicsemi.com/nordic/nordic-blog/b/blog/posts/essential-pin-planning-guidelines-for-the-nrf54l-series)
- [nRF54L15 最大连接数（DevZone，Nordic 工程师回复：实测 20 条）](https://devzone.nordicsemi.com/f/nordic-q-a/121576/nrf54l15-ble-max-ble-concurrent-connections)
- [NCS Bare Metal 发布](https://www.nordicsemi.com/Nordic-news/2025/08/Nordic-Semiconductor-launches-nRF-Connect-SDK-Bare-Metal-option-for-nRF54L-Series)、[Bare Metal v2.0.0 发布说明](https://nrfconnectdocs.nordicsemi.com/ncs-bm/latest/nrf-bm/release_notes/release_notes_2.0.0.html)
- [LCSC NRF54L15-QFAA-R 报价](https://www.lcsc.com/product-image/C42458750.html)
- [nRF54L15 DK 介绍（CNX Software，价格 39 美元）](https://www.cnx-software.com/2024/11/25/nrf54l15-dk-a-development-kit-for-nrf54l15-nrf54l10-and-nrf54l05-socs-with-bluetooth-thread-and-zigbee/)
