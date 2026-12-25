# 门锁开发板：nRF54L15 DK 上手与整套功能测试

这份文档只讲一件事：用一块 **nRF54L15 DK（PCA10156）** 加几个淘宝模块，搭出一把能刷卡、按密码、转电机、说话、检测门开关的台架门锁，并逐项测通。

- 固件：`firmware/lock/port/ncs`（nRF Connect SDK v3.4.3 / Zephyr），引脚全部在 `boards/nrf54l15dk_nrf54l15_cpuapp.overlay`
- 门锁逻辑、协议、平台和 nRF52840 DK 原型、EFR32 主板、模拟器是同一份代码，只有端口层不同
- 为什么选 nRF54L15、量产板怎么画，见 [nrf54l15-lock.md](nrf54l15-lock.md)；网关怎么搭，见 [../gateway/nrf52840-dk.md](../gateway/nrf52840-dk.md)

目录

1. [采购清单](#1-采购清单)
2. [第一步：Board Configurator 设置（必须先做）](#2-第一步board-configurator-设置必须先做)
3. [引脚分配与接线](#3-引脚分配与接线)
4. [编译、烧录、串口](#4-编译烧录串口)
5. [首次配置](#5-首次配置)
6. [逐项功能测试](#6-逐项功能测试)
7. [和网关、平台联调](#7-和网关平台联调)
8. [故障排查](#8-故障排查)
9. [已验证与未验证](#9-已验证与未验证)

---

## 1. 采购清单

括号里是淘宝搜索关键词。之前给 nRF52840 DK 原型买过的模块（DFPlayer、DRV8833、电机、门磁、电池盒）可以直接拿来用。

| # | 东西 | 数量 | 关键词 | 用途 | 说明 |
| --- | --- | --- | --- | --- | --- |
| 1 | nRF54L15 DK | 1 | — | 门锁主控 | 已买；配一根 USB-C 数据线 |
| 2 | RC522 读卡模块 | 1 | RC522 射频模块 IC卡感应 | 刷卡（NFC） | 一般送一张白卡和一个钥匙扣卡；**只能接 3.3 V** |
| 3 | 4x3 薄膜矩阵键盘 | 1 | 4x3 薄膜矩阵键盘 | 输密码 | 12 键（0–9、`*`、`#`），7 根线 |
| 4 | DFPlayer Mini | 1 | DFPlayer Mini MP3 播放模块 | 语音 | 自带 3 W 功放，串口 9600 控制 |
| 5 | TF 卡 | 1 | TF卡 1G–8G | 放语音文件 | FAT32 格式 |
| 6 | 喇叭 | 1 | 8欧 2W 喇叭 带线 | 语音 | 接 DFPlayer 的 SPK_1/SPK_2 |
| 7 | DRV8833 驱动板 | 1 | DRV8833 双路直流电机驱动板 | 电机 | 只用 A 路 |
| 8 | 电机 | 1 | 智能锁离合电机，或 N20 减速电机 6V | 电机 | 拆机锁的离合电机最理想 |
| 9 | 电池盒 | 1 | 4节5号电池盒 带开关 | 电机供电 | 6 V，和真锁一样 |
| 10 | MC-38 门磁 | 1 | MC-38 门磁开关 有线 | 门开关检测 | 干簧管，磁铁靠近时导通 |
| 11 | 杜邦线 | 公对母、母对母各 40 根 | 杜邦线 | 接线 | DK 排针是公针，模块多数也是公针 |
| 12 | 面包板 + 1 kΩ 电阻 | 1 + 几个 | 面包板 830孔 | 分电源、串电阻 | 3.3 V 和 GND 要分给好几个模块 |
| 13 | 逻辑分析仪（可选） | 1 | 24M 8通道 逻辑分析仪 | 调 SPI、串口 | 读卡器不响应时最快的排查手段 |

不需要买：蜂鸣器（DK 原型用语音代替）、指纹模块（量产板才有）、电阻分压（DK 没电池，电压用串口命令模拟）。

## 2. 第一步：Board Configurator 设置（必须先做）

nRF54L15 DK 出厂时有几件事会让外接模块不工作。**接任何线之前**，在电脑上装 [nRF Connect for Desktop](https://www.nordicsemi.com/Products/Development-tools/nRF-Connect-for-Desktop)，打开里面的 **Board Configurator**，USB 接上 DK，选中这块板，按下表改（VCOM1 保持打开，其余 4 项要改），然后点 Write config：

| 设置 | 改成 | 不改会怎样 |
| --- | --- | --- |
| **VDD** | **3.3 V** | 出厂是 1.8 V。RC522 是 3.3 V 器件，DRV8833 输入高电平要 2 V，DFPlayer 按 3.3 V 电平工作，1.8 V 下全部不可靠 |
| **External memory（外部 Flash）** | **关**（引脚走 P2 排针） | P2.00–P2.05 默认连着板载 MX25R64 Flash，不连排针。读卡器的 SPI 和键盘的两行都在这几个脚上 |
| **VCOM0** | **关** | VCOM0 是 P0.00–P0.03（UART_0），默认连着板载调试芯片，键盘的三列在这几个脚上 |
| **VCOM1** | **开（保持默认）** | VCOM1 是 P1.04–P1.07（UART_1），**门锁控制台就在 P1.04/P1.05 上**。关了它串口就一个字都没有 |
| **VCOM1 的 RTS/CTS（HWFC）** | **关** | P1.06/P1.07 是 VCOM1 的流控线，键盘的两行在这两个脚上。只关流控，VCOM1 的 TX/RX 保持连着 |

改完用万用表量一下 DK 排针上标 VDD 的脚对 GND，应该是 3.3 V。

注意：

- 有用户反映较旧版本的 Board Configurator 里找不到“外部存储”开关。先把 nRF Connect for Desktop 和 Board Configurator 升到最新；还是没有的话，读卡器和键盘第 3、4 行会不通，其余功能不受影响（见第 8 节）。
- **别按名字猜脚**：Board Configurator 里每个 VCOM 旁边会列出它的引脚，以引脚为准，要关的是 P0.00–P0.03 那一组，要留着的是 P1.04/P1.05。本文档早先版本把两个 VCOM 写反了（让人关掉 VCOM1），按那个设置控制台会完全没有输出；如果你按旧版设过，先在 Board Configurator 里恢复默认，再按上表改。
- 设置写在 DK 的电源管理芯片和调试芯片里，重新烧固件不会丢，只需要设一次。

## 3. 引脚分配与接线

### 3.1 引脚总表

DK 上 31 个 GPIO 的分配。“板载”是 DK 自己占的，不能动；“外接”是本固件给模块定的脚。

| 引脚 | 用途 | 类别 | 方向 | 备注 |
| --- | --- | --- | --- | --- |
| P0.00 | 键盘 C1（第 1 列） | 外接 | 入，上拉 | 要关 VCOM0 |
| P0.01 | 不用 | — | — | DevZone 有人报告这个脚在 DK 上当输入读不对，留空 |
| P0.02 | 键盘 C2 | 外接 | 入，上拉 | 要关 VCOM0 |
| P0.03 | 键盘 C3 | 外接 | 入，上拉 | 要关 VCOM0 |
| P0.04 | Button 3：反锁旋钮 | 板载 | 入 | |
| P1.00 / P1.01 | 32.768 kHz 晶振 | 板载 | — | |
| P1.02 / P1.03 | NFC 天线接口（芯片自带 NFC，门锁不用） | 板载 | — | 默认不连排针 |
| P1.04 / P1.05 | 控制台串口 TX / RX（VCOM1） | 板载 | — | 115200 8N1 |
| P1.06 | 键盘 R1（第 1 行） | 外接 | 出，开漏 | 要关 VCOM1 流控 |
| P1.07 | 键盘 R2 | 外接 | 出，开漏 | 要关 VCOM1 流控 |
| P1.08 | Button 2：室内设置键（短按开维护窗口，长按 10 s 本地复位） | 板载 | 入 | |
| P1.09 | Button 1：门磁模拟 | 板载 | 入 | |
| P1.10 | LED1：网关链路 READY | 板载 | 出 | |
| P1.11 | DFPlayer RX（串 1 kΩ） | 外接 | 出 | UARTE21，只发不收 |
| P1.12 | MC-38 门磁 | 外接 | 入，上拉 | 低 = 门关 |
| P1.13 | Button 0：刷演示卡 | 板载 | 入 | |
| P1.14 | LED3：未绑定 / 拒绝 | 板载 | 出 | |
| P2.00 | 键盘 R3 | 外接 | 出，开漏 | 要关外部存储 |
| P2.01 | RC522 SCK | 外接 | 出 | SPIM00，4 MHz |
| P2.02 | RC522 MOSI | 外接 | 出 | |
| P2.03 | 键盘 R4 | 外接 | 出，开漏 | 要关外部存储 |
| P2.04 | RC522 MISO | 外接 | 入 | |
| P2.05 | RC522 SDA（片选） | 外接 | 出 | 低有效 |
| P2.06 | DRV8833 AIN1 | 外接 | 出 | 跟踪调试脚，不用跟踪时空闲 |
| P2.07 | LED2：开门成功 | 板载 | 出 | |
| P2.08 | DRV8833 AIN2 | 外接 | 出 | |
| P2.09 | LED0：离合吸合 | 板载 | 出 | |
| P2.10 | DRV8833 SLP | 外接 | 出 | 高 = 工作 |

DK 只有 P1.11、P1.12 两个脚完全空闲，其余外接脚都是靠第 2 节关掉板载功能腾出来的，所以 31 个脚基本用满。RC522 的 RST 直接接 3.3 V、IRQ 不接，就是为了省脚（固件用软件复位和轮询）。

读卡 SPI 用的 P2.01/P2.02/P2.04/P2.05 和量产板 rev B 的 NFC_SCK/MOSI/MISO/CS 是同一组脚（[nrf54l15-lock.md 6.2 节](nrf54l15-lock.md#62-引脚表标准版卡--密码--指纹--蓝牙)），电机三根线也一样，量产时这部分固件不用改。

### 3.2 电源和地

```
 DK VDD（3.3 V）──┬── RC522 3.3V
                  └── （其他模块的逻辑电平都来自 DK 的 GPIO，不需要单独供电）
 DK 5V（P30/P31/P32 的 1 脚）── DFPlayer VCC
 电池盒 + ── DRV8833 VM
 电池盒 − ──┬── DRV8833 GND
            └── DK GND   ← 一定要共地
 DK GND ── RC522 GND、DFPlayer GND、门磁一根线
```

- **RC522 只能接 3.3 V**，接 5 V 会烧
- 电机不要从 DK 取电：电机启动电流几百毫安，会把 DK 拉复位
- DK 的 5 V 在 P30、P31、P32 三个电源排针的 1 脚（2、4 脚是 GND，3 脚不要接）

### 3.3 RC522 读卡模块

| RC522 引脚 | 接 DK | 说明 |
| --- | --- | --- |
| 3.3V | VDD（3.3 V） | 不能接 5 V |
| GND | GND | |
| SDA（有的标 SS、NSS、CS） | P2.05 | 片选 |
| SCK | P2.01 | |
| MOSI | P2.02 | |
| MISO | P2.04 | |
| RST | **VDD（3.3 V）** | 拉高 = 不复位；固件上电做软件复位 |
| IRQ | 不接 | 固件每 0.25 s 轮询一次 |

模块天线面朝外放，周围 3 cm 内不要有杜邦线团和金属，否则读卡距离会明显变短。

### 3.4 4x3 矩阵键盘

键盘有 7 根线：4 根行线（R1–R4）、3 根列线（C1–C3）。

```
        C1   C2   C3
 R1     1    2    3
 R2     4    5    6
 R3     7    8    9
 R4     *    0    #
```

| 键盘线 | 接 DK |
| --- | --- |
| R1 | P1.06 |
| R2 | P1.07 |
| R3 | P2.00 |
| R4 | P2.03 |
| C1 | P0.00 |
| C2 | P0.02 |
| C3 | P0.03 |

**排线顺序各家不一样**，接之前先认线：万用表打到通断档，按住“1”，找出哪两根线导通，就是 R1 和 C1；按住“5”找 R2 和 C2；按住“#”找 R4 和 C3；剩下的一根是 R3（按“7”确认）。常见的 7 针排线是从左到右 R1 R2 R3 R4 C1 C2 C3，但也有 C2 R1 C1 R4 C3 R3 R2 这种顺序。

接错也没关系：固件每按一个键都会打印 `key '5' (row 2, column 2)`，按下去打印的键不对，就对照打印的行列换线（第 6.6 节）。

键盘不需要电源，行线由固件轮流拉低，列线用芯片内部上拉。

### 3.5 DRV8833 电机驱动

| DRV8833 引脚 | 接到 |
| --- | --- |
| AIN1 | P2.06 |
| AIN2 | P2.08 |
| SLP（有的标 STBY、EEP） | P2.10。有的模块已经用跳线把它上拉了，那就不用接 |
| VM | 电池盒正极（6 V） |
| GND | 电池盒负极，**同时接 DK 的 GND** |
| AOUT1 / AOUT2 | 电机两根线；开、关方向反了就对调 |

### 3.6 DFPlayer Mini 语音

| DFPlayer 引脚 | 接到 |
| --- | --- |
| VCC | DK 5V（P30 的 1 脚） |
| GND | GND |
| RX | P1.11，中间串 1 kΩ 电阻 |
| TX | 不接（固件只发不收） |
| SPK_1 / SPK_2 | 喇叭两根线 |

TF 卡：根目录建 `MP3` 文件夹，放 `0001.mp3`–`0006.mp3`。Mac 上可以一键生成：

```sh
brew install ffmpeg
firmware/tools/make_voice.sh /Volumes/<TF卡名>
```

| 文件 | 内容 | 什么时候播 |
| --- | --- | --- |
| 0001 | 已开门 | 开门成功 |
| 0002 | 验证失败 | 卡、密码被拒，或者反锁时开门 |
| 0003 | 电量低，请更换电池 | 开门时电池低（`batt 4300` 模拟） |
| 0004 | 警报 | 防撬、电机故障等告警 |
| 0005 | 门锁未绑定 | 没绑定网关时开门，跟在 0001 后面播 |
| 0006 | 门已关 | 门磁从开变成关 |
| 0007 | 短促“滴”（脚本用 2.7 kHz 正弦波生成，不是语音） | 键盘每按一个键（数字、`*`、`#`；门铃键除外） |
| 0008 / 0009 | 卡片添加成功 / 卡片已删除 | 平台（或手机中继）给锁添加 / 删除一张卡 |
| 0010 / 0011 | 密码添加成功 / 密码已删除 | 同上，密码 |
| 0012 / 0013 | 指纹添加成功 / 指纹已删除 | 同上，指纹（DK 上没有指纹模块，只播提示） |
| 0014 / 0015 | 人脸添加成功 / 人脸已删除 | 同上，人脸 |
| 0016 | 添加失败，存储已满 | 凭证存满了（1000 条）还在添加 |
| 0017 | 用户已删除 | 删除一个用户的全部凭证（退宿） |
| 0018 | 全部凭证已清空 | 清空全部凭证 |
| 0019 / 0020 | 添加成功 / 删除成功 | 其他类型的凭证 |

同一种提示 3 秒内只播一次，所以平台一次下发几十张卡时只说一遍“卡片添加成功”。重发的指令（锁回 DUPLICATE）不播。哪些情况播什么由各芯片共用的代码决定（`lock_main_ble.c`、`lock_app.c` 调 `hal_prompt()`），编号表在 `firmware/lock/app/lock_voice.h`，端口只负责发声。以后换芯片，只要实现 `hal_prompt()` 就行。

按键“滴”声会打断正在播的语音（用户正在输入），排队的语音在它后面 0.25 s 接着播。

### 3.7 MC-38 门磁

两根线不分正负：一根接 P1.12，另一根接 GND。磁铁贴近（门关）时导通，P1.12 读到低电平；磁铁离开（门开）时内部上拉，读到高电平。

## 4. 编译、烧录、串口

### 4.1 装 SDK

用 nRF Connect for VS Code（扩展里装 nRF Connect SDK **v3.4.3** 和对应工具链），或者命令行：

```sh
nrfutil sdk-manager install v3.4.3
nrfutil sdk-manager toolchain launch --ncs-version v3.4.3 --shell   # 进入带 west 和编译器的 shell
```

### 4.2 编译、烧录

在仓库根目录：

```sh
west build -b nrf54l15dk/nrf54l15/cpuapp -d build/lock54 firmware/lock/port/ncs
west flash -d build/lock54
```

编译会同时生成 **MCUboot**（引导程序，0x0 起 62 KB）和门锁固件（slot0，0x10000 起），`west flash` 两个一起烧。门锁固件的版本号来自 `firmware/lock/port/ncs/VERSION`（现在是 1.1.0+0），MCUboot 用同一个版本号签名。用来远程升级的镜像是 `build/lock54/ncs/zephyr/zephyr.signed.bin`（第 8.6 节）。

第一次烧录如果报 readback protection，用 `west flash -d build/lock54 --recover`（会整片擦除）。**从没有 MCUboot 的旧版本升到这一版时**，也用 `west flash -d build/lock54 --erase` 整片擦除一次，然后重新做第 5 节的配置。

开发板用的是 MCUboot 自带的**开发签名密钥**（编译时会有警告），任何人都能签出它认的镜像；量产要换成自己的密钥，见 `firmware/lock/port/ncs/sysbuild.conf`。

VS Code 里：Add build configuration，板子选 `nrf54l15dk/nrf54l15/cpuapp`，应用目录选 `firmware/lock/port/ncs`，然后 Build、Flash。

### 4.3 串口

DK 插 USB 后电脑上出现两个串口。控制台在 DK 的 VCOM1（P1.04/P1.05）上，但电脑这边的编号和它不一一对应：在 macOS 上实测是名字以 `1` 结尾的那个（`/dev/cu.usbmodem...1`，nRF Connect Serial Terminal 里排第一个），Windows 上一般是编号小的那个 COM 口；哪个有输出就用哪个。115200 8N1，不开流控。macOS 上用 `cu.` 开头的设备名，`tty.` 的有时会卡住。

开机信息只在上电那一刻打印一次，串口晚打开就看不到；打开串口后按 RESET，或者敲 `info` 回车（串口不回显输入）。

```sh
screen /dev/cu.usbmodem0010577xxxxx1 115200    # 或用 VS Code 的 nRF Terminal、PuTTY、SSCOM
```

上电应该看到（没接的模块会提示 not found，不影响其他功能）：

```
smart-lock BLE lock prototype, nRF54L15 DK (PCA10156)
card reader: MFRC522 v2.0 (version 0x92) on SPIM00
not provisioned: 'sim 1 1 1' for room 101 of the demo platform, then 'save' ('help')
```

## 5. 首次配置

扮演演示平台 1 号楼 1 层 101 房的锁：

```
sim 1 1 1        ← EUI 5a00000000010101，密钥由演示主密钥派生，绑定网关 gw-1-1
save             ← 存储并重启
```

重启后打印 `lock running`。LED3 常亮表示还没绑定网关（`sim` 之后应该熄灭）。

其他配置命令（手工输入密钥、绑定指定网关、清空）和 nRF52840 DK 原型完全一样，见 [dk-lock-prototype.md 2.2 节](dk-lock-prototype.md#22-首次配置串口)。

## 6. 逐项功能测试

建议按顺序做：先不接任何模块把板子本身测通，再一个模块一个模块接上去测。每接一个模块前先断 USB。

**开门要凭证**：门锁只认平台下发过的卡和密码。只有一块 DK、没有网关时，刷卡和按密码都会被**拒绝**（LED3 长闪，说“验证失败”），这说明读卡、键盘和判定逻辑都在工作；要真正开门，用 `motor engage` 单独测电机，或者按第 7 节接网关和平台下发凭证。

### 6.1 板载按键和 LED（不接任何模块）

| 操作 | 预期 |
| --- | --- |
| `sim 1 1 1`、`save` | 重启后 `lock running`，LED3 熄灭 |
| 按 Button 0 | 串口 `button 0: card`，刷的是演示卡 `01020304`；没有凭证时被拒，LED3 长闪 |
| 按 Button 1 | `button 1: door open`，再按 `door closed` |
| 按一下 Button 2（室内设置键） | `button 2: setup key down` / `up`，然后 `setup key: maintenance window open for 3 min`：3 min 内手机可以连上门锁 |
| 按 Button 3 | `button 3: double-lock knob on/off` |
| `status` | 打印链路状态、门状态、电池、读卡器状态 |

| LED | 含义 |
| --- | --- |
| LED0 | 离合器吸合（门能开），自动上锁后熄灭 |
| LED1 | 网关链路已认证（READY） |
| LED2 | 短闪：开门成功 |
| LED3 | 常亮：没绑定网关；长闪：拒绝 / 告警 |

### 6.2 电机（DRV8833）

1. 按 3.5 节接线，电池盒开关打开
2. 串口 `motor engage`：电机正转约 0.15 s，串口 `clutch ENGAGED (door opens) (motor forward 150 ms)`，LED0 亮
3. 串口 `motor release`：电机反转，LED0 灭
4. 方向反了就对调 AOUT1/AOUT2

时序：转 150 ms，刹车 5 ms，然后让驱动芯片睡眠，和量产板一样。这个模块没有电流采样，不做堵转检测。

### 6.3 语音（DFPlayer）

1. 按 3.6 节接线，插 TF 卡，上电后等 3 s（模块要读卡）
2. 串口 `voice 1`：喇叭说“已开门”；`voice 1` 到 `voice 6` 逐个试
3. `vol 25` 调大音量（0–30，默认 20）
4. 按 Button 0（被拒）：喇叭说“验证失败”
5. 键盘每按一个键都有一声“滴”。没接键盘时可以逐个敲 `pin 1`、`pin 2`……，每条命令一声；`pin 123456#` 一次敲进去的话，几个“滴”挤在一起只听得到最后一声
6. 卡里要有 0007–0020：旧卡只有 0001–0006 的话，重新跑一次 `firmware/tools/make_voice.sh`

### 6.4 门磁（MC-38）

1. 按 3.7 节接线，磁铁贴着门磁
2. 上电后串口打印 `door sensor connected (closed)`，从这以后门状态以门磁为准（Button 1 不再起作用）
3. 拿开磁铁：`door sensor: OPEN`
4. 贴回去：`door sensor: closed`，喇叭说“门已关”

### 6.5 刷卡（RC522）

1. 按 3.3 节接线，上电后串口应该打印 `card reader: MFRC522 ... on SPIM00`
2. 把卡放到天线上方 1–3 cm：串口打印 `card 1A2B3C4D (SAK 08)`，卡号就是这张卡的 UID
3. 没下发凭证时随后打印拒绝，LED3 长闪，喇叭说“验证失败”——**这就说明读卡正常**
4. 卡一直放着只算一次；拿开 1.5 s 以上再放上来才算第二次刷卡
5. `nfc`：看读卡器统计（轮询次数、错误数、读到的卡数）

记下串口打印的卡号，第 7 节在平台上给这张卡发凭证时要用。

### 6.6 键盘（4x3）

1. 按 3.4 节接线
2. 依次按 1–9、`*`、0、`#`，串口应该逐个打印：

   ```
   key '1' (row 1, column 1)
   key '2' (row 1, column 2)
   ...
   key '#' (row 4, column 3)
   ```

3. 打印的键和按的不一样：看打印的行列号，把对应的行线或列线换一下。比如按“2”打印成 `'4' (row 2, column 1)`，说明 R1/R2 和 C1/C2 都接反了
4. 有一整行或一整列都没反应：检查那根线，以及第 2 节对应的设置（P0 的列要关 VCOM0，P1.06/P1.07 要关 VCOM1 流控，P2.00/P2.03 要关外部存储）
5. 输入 `123456#`：没下发密码时被拒——说明键盘到门锁逻辑是通的。`*` 清除已输入的数字，10 s 不按自动清除
6. 第一次按键会唤醒键盘并打开 30 s 手机钥匙窗口

### 6.7 蓝牙（只有一块 DK 时）

1. 手机装 nRF Connect，扫描。看不到锁的名字是正常的（广播里只有厂商数据），按 Company ID `0xFFFF` 过滤
2. 平时手机连不上（只允许绑定的网关连）；键盘任意键（或 `pin *`）后 30 s 内、按一下 Button 2 后 3 min 内可以连，能看到 SLB 服务 `5a1b0001-8f2c-4b6e-9d3a-6c0e5b7a1f00`

### 6.8 其他模拟命令

DK 没有的硬件用串口命令模拟：

| 命令 | 模拟 |
| --- | --- |
| `card <uid>` | 刷任意卡号（不用 RC522 也能测） |
| `pin 123456#` | 键盘输入（不用键盘也能测） |
| `bell` | 门铃 |
| `tamper`、`mechkey` | 防撬、机械钥匙开门（产生告警记录） |
| `batt 4300` | 电池低（DK 没电池，默认 6000 mV） |
| `knob on/off` | 反锁旋钮 |
| `setup`、`setup long` | 室内设置键短按、按住 10 s（和 Button 2 一样） |

## 7. 和网关、平台联调

要真正“刷卡开门”“密码开门”“远程开门”，凭证要从平台经网关下发到锁。需要：一台电脑跑演示平台，一块 nRF52840 DK + W5500 做网关（[../gateway/nrf52840-dk.md](../gateway/nrf52840-dk.md)）。步骤和 nRF52840 DK 门锁原型一样，见 [dk-lock-prototype.md 第 3 节](dk-lock-prototype.md#3-两块-dk-端到端联调)，门锁这边换成本板，按键和 LED 编号减 1。

用上真模块之后的验收：

| # | 操作 | 预期 |
| --- | --- | --- |
| 1 | 控制台给 101 远程开门 | 约 1 s 内电机正转、喇叭“已开门”、LED0 亮；5 s 后电机反转自动上锁 |
| 2 | 控制台给 101 发卡，卡号填第 6.5 节记下的 UID | 锁说“卡片添加成功”；刷这张卡 → 开门；平台 1 s 内收到开门记录；在控制台删掉这张卡，锁说“卡片已删除” |
| 3 | 控制台给 101 设密码，在键盘上输 `<密码>#` | 开门；连续错 5 次进入冻结并告警 |
| 4 | 开门后拿开门磁的磁铁不放回 | 超时后平台收到门未关告警 |
| 5 | 拔掉网关 USB | 门锁 6 s 内断开、LED1 灭；本地刷卡、密码照常开门，记录排队 |
| 6 | 网关重新上电 | 门锁自动重连，排队的记录补传 |
| 7 | 拔掉门锁 USB 再插上 | 网关不报 `replayed frame`（帧计数器已保存） |

### 7.1 手机蓝牙开门（电脑当手机）

还没有住户 App 时，用电脑（要有蓝牙）扮演手机：`tools/maint/slmaint.py open` 先向平台申请一把手机钥匙（令牌公开部分 + K_ph），再用它连锁、回 CHALLENGE、发 OPEN，最后验锁回的 RESULT 回执（协议第 11.4 节）。前提：锁已经通过网关连上平台并对过时（令牌有效期要按锁的时钟判断）。

```sh
cd tools/maint && pip install bleak cryptography
python slmaint.py scan                      # 列出附近的锁（Company ID 0xFFFF）和地址
```

macOS 上 bleak 拿不到真实的蓝牙 MAC，用的是系统给的 UUID（形如 `1A2B3C4D-....`），所以地址要用 `scan` 打印出来的那一列，不要用锁开机日志里的 `BLE address`；Linux / Windows 上两者一样。锁平时只让网关连，`scan` 之前和 `open` 之前都要先碰一下键盘（或串口敲 `pin *`）打开 30 s 手机窗口。

```sh
# 碰一下键盘，30 s 内执行：
python slmaint.py open --platform http://localhost:8080 --lock 5a00000000010101 --address <scan 看到的地址>
```

| # | 操作 | 预期 |
| --- | --- | --- |
| 1 | 按上面执行 | 脚本打印 `OPEN: OK (receipt verified)`；锁开门（电机、语音、LED0），串口打印 `phone key checked`；控制台出现“平台给用户 1 签发手机蓝牙钥匙”和一条开门记录（凭证类型手机） |
| 2 | 不碰键盘直接 `open` | 连不上（不在手机窗口内，锁只让网关连） |
| 3 | 室内反锁（串口 `knob on`）后再 `open` | `OPEN: DOUBLE_LOCKED`，门不开（从外面开不了反锁的门，宿管钥匙也一样）。测完 `knob off` |
| 4 | 拔掉网关 | 已经签发的钥匙照样能开门（手机钥匙不需要网关在线），记录在网关恢复后补传 |

真手机开门用测试小程序 [tools/miniprogram/ble-open](../../tools/miniprogram/ble-open/README.md)：微信开发者工具导入、测试号真机预览，平台地址填 Mac 的局域网 IP。nRF Connect 只能看广播、连上看服务和 18 字节的 CHALLENGE，算不了 OPEN 的 proof。

## 8. 协议 v1.1 新功能测试

对应 [lock-protocol.md](lock-protocol.md) 里标【新增】的部分。8.1–8.4 只要一块 DK 和电脑；8.5 要电脑有蓝牙；8.6–8.8 要第 7 节的网关和平台。平台接口都在 lock-protocol.md 第 25.4 节，下面的 `{lock}` 用锁的 EUI（`5a00000000010101`）。

### 8.1 产测写号（串口，第 19 节）

串口直接敲（回复各占一行，失败行以 `err ` 开头，串口不回显输入）：

| 输入 | 预期回复 |
| --- | --- |
| `info` | `info role=lock fw=1.1.0+0 eui=- prov=0`（已配置过的显示 EUI 和 `prov=1`） |
| `devid` | `devid <16 位十六进制>`（芯片 FICR 里的 64 位 ID，每块板不同） |
| `eui 5a00000000010203` | `eui ok` |
| `klink 30313233343536373839616263646566` | `klink ok`（即 ASCII `0123456789abcdef`） |
| `kapp 66656463626139383736353433323130` | `kapp ok`（即 ASCII `fedcba9876543210`） |
| `kcv` | `kcv klink=0b9b15 kapp=b62c2f`（和 19.3 节的例子一致；串口从不打印密钥本身） |
| `klink 12` | `err bad hex` |
| `save` | `save ok`，然后重启；再 `info` 显示 `prov=1` |
| 已写号后再 `eui ...` | `err provisioned (type 'erase' first)` |

用产线工具整套跑一遍（PR 27 的 `tools/provision/slprov.py`）：先 `erase` 让板子回到未写号，然后

```sh
cd tools/provision && pip install -r requirements.txt
python slprov.py lock --port /dev/tty.usbmodem...1 --pubkey import.pub --out batch.csv
```

预期：工具读 `devid` 当 EUI，写随机密钥，比对 `kcv`，`save` 后等重启再比对一次，`batch.csv` 多一行。注意这样写出来的锁用的是随机密钥，演示平台不认识它（平台要导入 batch.csv）；测完 `erase` 再 `sim 1 1 1` + `save` 回到演示配置。

### 8.2 安装模式与体验模式（第 4 节）

```
erase
sim 1 1 1
bind none        ← 只要身份和密钥，不要绑定
save
```

| # | 操作 | 预期 |
| --- | --- | --- |
| 1 | 重启后看日志 | `lock running, firmware 1.1.0+0 (install mode: any card / 123456# opens until bound)`；`status` 显示 `INSTALL MODE` |
| 2 | 刷任意卡（或 `card 01020304`） | 开门（体验模式） |
| 3 | `pin 123456#` | 开门 |
| 4 | 按住 Button 2 不放 10 s（或 `setup long`） | `setup key held 10 s: install mode, records and settings cleared`，仍是安装模式 |
| 5 | 网关和平台起来后，平台 `POST /api/locks/{lock}/bind`（不带参数用楼层布局的主备网关） | 锁被网关连上、认证、收到绑定，`status` 变成 `bound`；再刷陌生卡被拒绝 |

安装模式下任何中心设备都能连（网关靠 K_link 认证，手机靠维护令牌登录），所以第 5 步前网关不需要事先知道这把锁的地址。

### 8.3 室内设置键（第 17.4 节）

在**已绑定**的锁上：

| 操作 | 预期 |
| --- | --- |
| 短按 Button 2 | `maintenance window open for 3 min`，3 min 内手机能连上（8.5） |
| 按住 Button 2 10 s | **不复位**；`bound lock, not reset (alarm sent)`；平台收到告警 8（未授权的恢复出厂尝试）；同时打开 3 min 维护窗口 |

### 8.4 查询指令（第 14.4 节）

平台对 101 依次发：

```sh
P=http://localhost:8080
curl -X POST $P/api/locks/5a00000000010101/query -d '{"what":"devinfo"}'
curl -X POST $P/api/locks/5a00000000010101/query -d '{"what":"config"}'
curl -X POST $P/api/locks/5a00000000010101/query -d '{"what":"creds","cred_type":1,"cred_id":"<6.5 节记下的卡号>"}'
curl -X POST $P/api/locks/5a00000000010101/query -d '{"what":"ota"}'
curl $P/api/locks/5a00000000010101/device
```

预期：DEV_INFO 回 FW_VER 1.1.0+0、MODEL `SL-DK54`、BIND_STATE 1、UPTIME_S、RESET_CAUSE（刚烧录是 5 复位脚或 2 软件）、OTA_SIZE（约 696 KB）和两条网关绑定；CONFIG_GET 回全部配置项（含时区 CFG_TZ_OFFSET）；发过的卡 CRED_QUERY 回 OK，没发过的回拒绝；OTA_QUERY 回状态 0（空闲）。

### 8.5 手机维护通道（第 11.5 节）

没有安装 App 时，用电脑当手机：`tools/maint/slmaint.py`（电脑要有蓝牙，`pip install bleak cryptography`）。

```sh
cd tools/maint
python slmaint.py package --platform http://localhost:8080 --lock 5a00000000010101 --ops devinfo,status > pkg.json
# 锁上短按 Button 2（已绑定时要先开维护窗口；安装模式不用）
python slmaint.py run --pkg pkg.json --address <锁的地址：Linux/Windows 用开机日志的 BLE address，macOS 用 slmaint.py scan 打印的 UUID> --upload http://localhost:8080
```

预期：`maintenance login: OK (receipt verified)`；每条指令打印 `reply N bytes`；平台收到回执。锁的串口打印 `maintenance session open`，平台记录里多一条维护登录（来源 6）。

| # | 再测 | 预期 |
| --- | --- | --- |
| 1 | 安装模式的锁（8.2）用 `--ops bind` | 经手机完成绑定，网关随后连上来 |
| 2 | 60 s 不做任何事（脚本跑完后连接保持时） | 锁断开手机 |
| 3 | 改 pkg.json 里 `phone_key` 一个字符再 run，连续 5 次 | 每次 `DENIED`；第 6 次用正确的包也被拒，3 min 后恢复 |
| 4 | 用 `--ops factory-reset` | 见 8.7 |

手机 OTA（RELAY_DOWN + 手机 OTA_DATA）要安装 App 配合，这里只有单元测试覆盖（`firmware/lock/tests/test_ble.c`）。

### 8.6 固件升级（经网关，第 18 节）

1. 做一个新版本：把 `firmware/lock/port/ncs/VERSION` 的 `PATCHLEVEL` 改成 1，编到另一个目录（板子上跑的还是 1.1.0）：

   ```sh
   west build -b nrf54l15dk/nrf54l15/cpuapp -d build/lock54-v111 firmware/lock/port/ncs
   ```

2. 上传镜像并对 101 升级：

   ```sh
   curl -X POST "$P/api/ota/images?version=1.1.1+0" --data-binary @build/lock54-v111/ncs/zephyr/zephyr.signed.bin
   curl -X POST $P/api/locks/5a00000000010101/ota -d '{"image_id":"<上一步返回的 id>"}'
   watch -n 2 curl -s $P/api/locks/5a00000000010101/ota
   ```

| # | 观察 | 预期 |
| --- | --- | --- |
| 1 | 第一块数据到达 | 锁打印 `OTA: clearing the update slot`；`status` 里 OTA receiving，字节数在涨（约 2–4 KB/s，170 KB 约 1 分钟） |
| 2 | 传到一半拔掉网关 USB，过 30 s 再插上 | 平台重新 OTA_BEGIN，锁从最后保存的 4 KB 整数倍处续传，不从 0 开始 |
| 3 | 收完 | EVT_OTA RECEIVED → 平台发 OTA_APPLY → 锁校验 SHA-256 和 MCUboot 镜像头 |
| 4 | 门开着（门磁或 Button 1）时 | 锁等着不重启；关门、上锁后 3 s 内上报 APPLYING 并重启 |
| 5 | 重启后 | MCUboot 交换镜像（几秒），锁打印 `firmware 1.1.1+0`；连上网关后 `OTA: new image confirmed`，平台收到 CONFIRMED，会话状态 confirmed |
| 6 | 再拔插一次 USB | 仍是 1.1.1（已确认，不会回滚） |

### 8.7 恢复出厂（第 17 节）

```sh
curl -X POST $P/api/locks/5a00000000010101/factory-reset -d '{"scope":"all"}'
```

| # | 观察 | 预期 |
| --- | --- | --- |
| 1 | 锁回 OK 后 | 等网关确认这条结果（最多 3 s，scope 含日志时先把记录发完，最多 10 s），打印 `factory reset done, restarting` |
| 2 | 重启后 | 安装模式（`INSTALL MODE`），凭证、配置、记录清空；`info` 里 EUI 和密钥还在（`prov=1`） |
| 3 | 用 8.2 第 5 步重新绑定 | 正常 |
| 4 | 再发一次 factory-reset，在锁回 OK 后 1 s 内拔掉 USB | 重新上电时打印 `finishing a factory reset interrupted by a restart`，照样完成 |
| 5 | 旧授权重放（AUTH_NO 不大于锁记下的值） | 回 DENIED。平台每次自动递增 AUTH_NO，台架上不好手工构造，由单元测试 `test_v11_factory_reset` 覆盖 |

### 8.8 升级失败回滚

1. VERSION 的 `PATCHLEVEL` 改成 2，带“自检必失败”的测试选项编译：

   ```sh
   west build -b nrf54l15dk/nrf54l15/cpuapp -d build/lock54-bad firmware/lock/port/ncs -- -Dncs_CONFIG_SL_OTA_SELFTEST_FAIL=y
   ```

2. 按 8.6 上传 `build/lock54-bad/ncs/zephyr/zephyr.signed.bin`（version 写 `1.1.2+0`）并升级。

预期：锁重启进 1.1.2，连上网关后打印 `OTA: self-test fails on purpose`，不确认就重启；MCUboot 把 1.1.1 换回来；旧固件启动后打印 firmware 1.1.1，平台收到 EVT_OTA ROLLED_BACK（reason 6 自检失败），会话 failed。

再试一个“签名不对”的：上传时 version 写成 `1.1.3+0`（和镜像头不符），预期 OTA_APPLY 回 VERIFY_FAIL，锁不重启。

测完把 VERSION 改回 1.1.0。

## 9. 故障排查

| 现象 | 排查 |
| --- | --- |
| `card reader: not found (version 0x00)` 或 `0xff` | 1) Board Configurator 里外部存储关了没有，VDD 是不是 3.3 V；2) 接线：SDA→P2.05、SCK→P2.01、MOSI→P2.02、MISO→P2.04，MOSI/MISO 最容易接反；3) RST 是否接了 3.3 V（悬空或接地时芯片一直在复位）；4) 用逻辑分析仪看 P2.01 有没有时钟 |
| 读卡器找到了但刷卡没反应 | 卡要贴近天线（1–3 cm）；`nfc` 看 errors 是否在涨；送的白卡有的是 125 kHz ID 卡，RC522 读不了，要用 13.56 MHz 的 IC 卡（M1 卡、校园卡、门禁卡） |
| 刷卡时 DK 复位或读卡不稳 | RC522 开射频时电流约 100 mA，从 DK VDD 取电不够时，改用一个 AMS1117-3.3 模块从 5V 降压给 RC522 供电（GND 仍和 DK 共地） |
| 键盘某个键打印的不对 | 行列线接错，按 6.6 节对照行列号换线 |
| 键盘整行 / 整列没反应 | 那一行或列对应的 Board Configurator 设置（第 2 节）；P0 的三列关 VCOM0，P1.06/P1.07 关 VCOM1 流控，P2.00/P2.03 关外部存储 |
| 一按键盘就乱打印很多键 | 列线（P0.00/02/03）和行线接反了，或者有两根线短路 |
| 电机不转 | 先用 `motor engage` 单独测；电池盒开关、VM 是否 6 V、电池盒负极和 DK GND 是否接在一起、SLP 是否为高（或模块上的跳线是否插着） |
| 喇叭没声音 | 用 `voice 1` 单独测；TF 卡里有没有 `MP3/0001.mp3`；VCC 是否接的 5V；RX 是否接在 P1.11 上并串了 1 kΩ；上电后等 3 s |
| 门磁没反应 | 串口应该打印过 `door sensor connected (closed)`；万用表量门磁两根线，磁铁靠近时应该导通 |
| 串口什么都没有 | Board Configurator 里 VCOM1（P1.04–P1.07）必须开着，只关它的流控；两个串口都试一下，115200；打开串口后按 RESET 或敲 `info` 回车。不确定时先在 Board Configurator 里恢复默认，有输出了再按第 2 节逐项改 |
| 控制台每 10 秒刷一条“发现缺失的开门/告警记录 #1 起 16 条，下发补传” | 锁重启过：重启前还没上传的记录只在内存里，重启后丢了，序号也会跳过一段。平台补传一两次拿不回来就会记一条“在锁上已不存在，不再补传”然后停止（旧版平台会一直重试，`git pull` 后重新编译平台即可） |
| 一直广播、网关不连 | 见 [dk-lock-prototype.md 第 7 节](dk-lock-prototype.md#7-故障排查) |
| 升级后一直停在旧版本，没有 APPLYING | 门没关好、反锁着门或电量不是“正常”、手机连着都会等；`status` 看 OTA 状态，verified 就是在等条件 |
| `west flash` 后串口没有输出、反复重启 | 从没有 MCUboot 的旧固件升级过来时要整片擦除一次：`west flash -d build/lock54 --erase`，然后重新 `sim 1 1 1` + `save` |
| slmaint.py 连不上 | `open` 要先碰键盘（30 s 窗口），`run` 要先短按 Button 2（3 min 窗口）；macOS 地址用 `slmaint.py scan` 打印的 UUID，Linux/Windows 用开机日志的 `BLE address`；Linux 上 BlueZ 要先 `bluetoothctl power on` |

## 10. 已验证与未验证

| 项 | 状态 |
| --- | --- |
| 固件（含 RC522、矩阵键盘、v1.1 新功能）在 NCS v3.4.3 + Zephyr SDK 1.0.1 下编译通过（`nrf54l15dk/nrf54l15/cpuapp`，sysbuild + MCUboot swap-using-move），无新增警告；门锁固件 172 KB / slot 696 KB，RAM 89 KB / 256 KB；MCUboot 40 KB；签名镜像头版本 1.1.0+0 | 已验证 |
| v1.1 门锁逻辑（查询、体验模式、恢复出厂含断电续做和 AUTH_NO 防重放、OTA 续传/缺口/哈希错/试运行确认/自检失败回滚、手机维护登录与中继、设置键）| 主机单元测试覆盖，含 lock-protocol.md 22.2 的 N4、N5、N7 向量和 19.3 KCV 向量；160 把虚拟锁的 BLE 端到端模拟通过 |
| MCUboot 交换、RRAM 写升级槽、`boot_request_upgrade` / `boot_write_img_confirmed`、hwinfo 读 devid 和复位原因 | 编译和链接通过，**没在板子上跑过**，按 8.6–8.8 验证 |
| `tools/maint/slmaint.py` | 协议计算对过 N4 向量；蓝牙部分（bleak）没有实际连过锁 |
| RC522 驱动（`firmware/lock/drivers/fm17550.c`）的寻卡、防冲突、选卡流程 | 主机单元测试用模拟芯片验证过；没在真 RC522 上跑过 |
| 引脚分配 | 按 nRF54L15 DK 硬件用户手册 v1.0.0 的 GPIO 表和 Board Configurator 说明定的，没有上板实测 |
| 上 DK 实测：每个模块、蓝牙、和网关联调 | **未验证**，按本文第 6、7 节逐项测，测到的问题记在 thread 里 |
| Board Configurator 里“外部存储”开关在旧版本中可能没有 | 来自 DevZone 用户反馈，没有亲自确认 |

资料来源：[nRF54L15 DK 硬件用户手册 v1.0.0](https://www.mouser.lt/pdfDocs/nRF54L15-DK_UG.pdf)、[DK 连接器与 GPIO 分配](https://docs.nordicsemi.com/r/bundle/ug_nrf54l15_dk/page/ug/nrf54l15_dk/hw_desription/connector_if.html)、[DK 外部存储](https://docs.nordicsemi.com/r/bundle/ug_nrf54l15_dk/page/ug/nrf54l15_dk/hw_desription/external_memory.html)、[DevZone：关闭 DK 外部存储](https://devzone.nordicsemi.com/f/nordic-q-a/124368/nrf54l15-dk-disabling-external-memory)、[DevZone：DK 上 P0.01 当输入的问题](https://devzone.nordicsemi.com/f/nordic-q-a/128955/nrf54l15-p0-01-cannot-be-configured-used-as-gpio-input-while-p0-03-works/570423)。
