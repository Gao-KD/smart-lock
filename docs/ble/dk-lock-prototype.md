# 门锁原型：在 nRF52840 DK 上跑门锁固件

把 Nordic **nRF52840 DK（PCA10056）**烧成一把门锁，用来在台架上联调蓝牙网关。它跑的门锁逻辑（`lock_main_ble` / `ble_node` / `lock_app`）和量产门锁是同一份代码，只是用 DK 的按键、LED 和串口代替读卡器、键盘、门磁和电机。代码在 `firmware/lock/port/nrf52`。

- 网关（另一块 DK + W5500）：[../gateway/nrf52840-dk.md](../gateway/nrf52840-dk.md)，SDK、工具链、板子设置、烧录方法都以那篇为准
- 门锁协议：[lock-firmware-guide.md](lock-firmware-guide.md)
- 旧的 nRF52 DK（nRF52832）也能跑：`make BOARD=pca10040`，凭证数降到 200（RAM 只有 64 KB），引脚见 `board_dk.h`

目录

1. [需要几块 DK](#1-需要几块-dk)
2. [编译、烧录、配置、操作](#2-编译烧录配置操作)
3. [两块 DK 端到端联调](#3-两块-dk-端到端联调)
4. [只有一块 DK 时能验证什么](#4-只有一块-dk-时能验证什么)
5. [RAM 与 Flash](#5-ram-与-flash)
6. [已验证与未验证](#6-已验证与未验证)
7. [故障排查](#7-故障排查)

---

## 1. 需要几块 DK

网关和门锁要通过真实蓝牙互相连接，PC 上的模拟网关和模拟锁不走真实蓝牙，所以：

| 手上的板子 | 能做什么 |
| --- | --- |
| 1 块 DK | 当网关时，验证以太网、MQTT、平台在线和对时；当门锁时，用手机 nRF Connect 看广播和 GATT 服务（第 4 节）。都不能单独完成端到端开门 |
| **2 块 DK** | 一块网关（+ W5500），一块门锁，配合电脑上的演示平台跑完第 3 节的全部验收 |
| 2 块 DK + 量产锁板 | 门锁主板（EFR32FG28）到手后用网关直接连它，DK 门锁留作对照 |

## 2. 编译、烧录、配置、操作

### 2.1 编译与烧录

```sh
cd firmware/lock/port/nrf52
make                                         # → build/pca10056/smartlock_lock_pca10056.hex
make nrfutil_flash_softdevice                # 每块板一次（已烧过 S140 可跳过）
make nrfutil_flash                           # 或 make flash_softdevice && make flash
```

不需要 W5500，也不用接线。SDK 放在 `~/nRF5_SDK_17.1.*` 时直接 `make`，路径和 macOS 注意事项见网关文档第 3 节。这块板之前烧过网关时，先 `make nrfutil_erase` 再烧，清掉网关留在 Flash 里的配置。

### 2.2 首次配置（串口）

```
smart-lock BLE lock prototype, nRF52840 DK (PCA10056)
SoftDevice: 2 peripheral links, needs app RAM from 0x2000xxxx
BLE address xx:xx:xx:xx:xx:xx (random static)
not provisioned: 'sim 1 1 1' for room 101 of the demo platform, then 'save' ('help')
```

扮演演示平台 1 号楼 1 层 101 房的锁：

```
sim 1 1 1                    ← EUI 5a00000000010101，K_link/K_app 由演示主密钥派生，绑定 gw-1-1（主网关）
save                         ← 存入 Flash 并重启
```

`sim <楼> <层> <房> [每层房间数=10] [层数=1] [每台网关间数=10]`：后三个参数与平台启动参数 `-rooms -floors -locks-per-gw` 一致时，锁绑定的主/备网关和平台、模拟器的规则完全相同（多层时会自动带上备网关）。

不用演示密钥时逐项输入（量产锁的密钥走 [provisioning.md](../provisioning.md) 的流程，这里只是台架手工写入）：

| 命令 | 含义 |
| --- | --- |
| `eui <16 位十六进制>` | 锁 EUI |
| `klink <32 位十六进制>` / `kapp <32 位十六进制>` | K_link / K_app |
| `bind <主网关 EUI> <地址\|demo> [<备网关 EUI> <地址\|demo>]` | 绑定网关；地址是网关 `status` 里显示的 BLE 公共地址（12 位十六进制，高位在前），`demo` = 取 EUI 低 6 字节 |
| `grp <0\|1> <K_grp_link> <K_grp_app>` | 第 0/1 台绑定网关的组播密钥 |
| `show` / `save` / `erase` / `reboot` | 查看 / 保存并重启 / 清空身份、计数器、绑定 / 重启 |

平台通过 CFG_BLE_GW 改了绑定之后，新绑定存在 Flash 里，重启后优先于 `bind` 的值。

### 2.3 按键、指示灯、串口模拟

| 按键 | 模拟 |
| --- | --- |
| 按键 1 | 刷卡（UID 默认 `01020304`，`cardbtn <uid>` 可改） |
| 按键 2 | 门磁：开门 / 关门切换 |
| 按键 3 | 触摸键盘：唤醒键盘并打开 30 s 手机钥匙窗口（广播带 PHONE 标志、手机可连） |
| 按键 4 | 室内反锁旋钮：开 / 关切换 |

| LED（低电平亮） | 含义 |
| --- | --- |
| LED1 | 离合器吸合（= 此刻门能打开），自动上锁后熄灭 |
| LED2 | 网关链路已认证（READY） |
| LED3 | 短闪：开门成功（OK） |
| LED4 | 常亮：没有绑定网关；长闪：拒绝 / 告警 |

| 串口命令 | 模拟 |
| --- | --- |
| `card <uid>` | 刷任意卡号（4–10 字节十六进制） |
| `pin <按键序列>` | 键盘输入，例如 `pin 123456#`（`*` 清除，`#` 确认，虚位密码直接多输几位） |
| `bell` | 按门铃（访客呼叫，平台确认后远程开门） |
| `door open\|closed`、`knob on\|off` | 门磁、反锁旋钮 |
| `tamper`、`mechkey` | 防撬、机械钥匙开门（产生告警记录） |
| `batt <mV>` | 设定电池电压（DK 没有电池，默认 6000 mV），例如 `batt 4300` 触发低电量 |
| `status` | 链路状态、门状态、待传记录、收发计数 |

注意：门锁原型没有低功耗睡眠（DK 用 USB 供电，台架不测功耗），凭证只保存在 RAM 里（与参考移植一致，重启后由平台重新下发），本地开门只认平台下发过的卡和密码。

### 2.4 电机、语音、门磁（可选外接模块）

不接这些模块，原型照样能跑：LED1 代表离合，按键 2 代表门磁。接上之后，开门时电机会真的转，喇叭会说"已开门"，门磁读到的是门的真实开关状态。量产板用的是 DRV8837 加无源蜂鸣器（[board-spec.md](../hardware/board-spec.md)）。原型这里换成同系列、模块好买的 DRV8833，语音用 DFPlayer Mini。

**采购**（括号里是淘宝搜索关键词）

| # | 东西 | 关键词 | 说明 |
| --- | --- | --- | --- |
| 1 | 语音模块 | DFPlayer Mini MP3 播放模块 | 自带 3 W 功放，串口 9600 控制 |
| 2 | TF 卡 | TF卡 1G–8G | FAT32 格式 |
| 3 | 喇叭 | 8欧 2W 喇叭 带线 | 直接接 DFPlayer 的 SPK_1/SPK_2 |
| 4 | 电机驱动 | DRV8833 双路直流电机驱动板 | 只用 A 路 |
| 5 | 电机 | 智能锁离合电机，或 N20 减速电机 6V | 拆机锁的离合电机最理想 |
| 6 | 电机电源 | 4节5号电池盒 带开关 | 6 V，和真锁一样 |
| 7 | 门磁 | MC-38 门磁开关 有线 | 干簧管，磁铁靠近时导通 |
| 8 | 杂项 | 杜邦线、1 kΩ 电阻 | |

**接线（nRF52840 DK，括号里是 Arduino 排针标号）**

| 模块引脚 | 接到 |
| --- | --- |
| DFPlayer VCC / GND | DK 的 5V / GND |
| DFPlayer RX | P1.04（D3），中间串 1 kΩ。DFPlayer 的 TX 不接，固件只发不收 |
| DFPlayer SPK_1 / SPK_2 | 喇叭 |
| DRV8833 AIN1 / AIN2 | P1.06（D5）/ P1.07（D6） |
| DRV8833 SLP（有的板子标 STBY 或 EEP） | P1.08（D7），高电平工作。有的模块已经用跳线把这个脚上拉了，那就不用接 |
| DRV8833 VM / GND | 电池盒正极 / 电池盒负极，**电池盒负极还要接 DK 的 GND** |
| DRV8833 AOUT1 / AOUT2 | 电机两根线。如果开、关方向反了，对调这两根 |
| 门磁两根线 | 一根接 P1.05（D4），另一根接 GND |

nRF52 DK（PCA10040）上：电机接 P0.22、P0.23、P0.24（D10–D12），门磁接 P0.03（A0）。nRF52832 只有一个串口，已经被控制台占用，所以不支持语音。

**语音文件**：TF 卡根目录建一个 `MP3` 文件夹，放进 `0001.mp3` 到 `0006.mp3`，文件编号对应 `board_dk.h` 里的 `VOICE_*`。在 Mac 上可以用脚本一键生成：

```sh
brew install ffmpeg
firmware/tools/make_voice.sh /Volumes/<TF卡名>
```

| 文件 | 内容 | 什么时候播 |
| --- | --- | --- |
| 0001 | 已开门 | 开门成功（HAL_IND_OK） |
| 0002 | 验证失败 | 卡、密码被拒，或者反锁时开门 |
| 0003 | 电量低，请更换电池 | 开门时电池低（用 `batt 4300` 模拟） |
| 0004 | 警报 | 防撬、电机故障等告警 |
| 0005 | 门锁未绑定 | 没绑定网关时开门，跟在 0001 后面播 |
| 0006 | 门已关 | 门磁从开变为关 |

想换成自己录的声音也可以，文件名保持这几个编号就行。

**动作和时序**：开门时电机正转 150 ms，然后刹车 5 ms，接着让驱动芯片睡眠，时序和量产板的 `BOARD_MOT_DRIVE_MS` 一样；自动上锁时电机反转，时序相同。DRV8833 模块没有电流采样电阻，所以原型上不做堵转检测，电机就按固定时间转完。几条语音之间间隔 1.8 s。DFPlayer 上电后要花 1–3 s 读卡，固件上电 3 s 后才会设置音量。

门磁的判断：固件第一次读到"关"（低电平）以后才会接管门状态，所以没接门磁时按键 2 照样可用。门磁的逻辑是：磁铁靠近（门关着）时引脚接地，读到低电平；磁铁离开（门开了）时内部上拉，读到高电平。

**测试命令**

| 命令 | 作用 |
| --- | --- |
| `motor engage` / `motor release` | 单独让电机正转或反转一次 |
| `voice 1` … `voice 6` | 播放对应的语音文件 |
| `vol 0`–`vol 30` | 调音量（默认 20） |

一个完整的流程：按键 1 刷卡，电机正转，喇叭说"已开门"；拉开门（磁铁离开门磁），串口打印 `door sensor: OPEN`；关上门，喇叭说"门已关"；5 s 后电机反转上锁。

## 3. 两块 DK 端到端联调

```
 平台电脑（演示平台 + MQTT broker + Web 控制台 :8080）
        │ 以太网
 DK #1 网关 + W5500  ── BLE ──  DK #2 门锁原型（101 房）
```

1. **平台**（电脑上，仓库根目录）：

   ```sh
   (cd platform && go build -o ../.blesim/bin/platform ./cmd/platform)
   .blesim/bin/platform -embedded-broker :1883 -mqtt tcp://127.0.0.1:1883 -http :8080 -locksim "" \
     -building 1 -floors 1 -rooms 10 -locks-per-gw 10
   ```

2. **DK #1 网关**：按 [../gateway/nrf52840-dk.md](../gateway/nrf52840-dk.md) 接 W5500，再 `sim 1 1` + broker/ntp/dhcp + `save`。约 5 s 后控制台 `gw-1-1` 在线。
3. **DK #2 门锁**：第 2 节，`sim 1 1 1` + `save`。
4. 两块板放在一米之内，几秒后：
   - 门锁串口：`gateway 00:00:00:00:01:01 connected`，随后链路 READY，**LED2 亮**；
   - 网关串口：`lock 5a00000000010101 link up (primary, boot, rssi -xx)`，LED3 亮；
   - 控制台 101 房在线。

验收（对应 [lock-firmware-guide.md](lock-firmware-guide.md) 第 16.2 节）：

| # | 操作 | 预期 |
| --- | --- | --- |
| 1 | 控制台给 101 远程开门 | 1.1 s 内门锁 LED1 亮、LED3 闪，串口 `clutch ENGAGED`，控制台显示成功；5 s 后自动上锁 |
| 2 | 控制台给 101 发卡，卡号 `01020304` | 按 DK #2 的按键 1 → 开门；平台 1 s 内收到开门记录 |
| 3 | 控制台给 101 设密码，串口 `pin <密码>#` | 开门；错 5 次进入试错冻结并告警 |
| 4 | 按键 2 开门不关 | 超时后平台收到门未关告警 |
| 5 | 拔掉 DK #1 的 USB（网关断电） | 门锁 6 s 内 `gateway link down`、LED2 灭、开始广播；本地刷卡照常开门、记录排队（`status` 看 queued records） |
| 6 | 网关重新上电 | 门锁自动重连，排队的记录按序补传 |
| 7 | DK #2 断电重启 | 网关不报 `replayed frame`（帧计数器已持久化） |
| 8 | 按键 3 后用手机 nRF Connect 扫描 | 30 s 内广播带 PHONE 标志、手机可以连接（完整手机开门要演示 App 或 `bledemo` 的手机流程） |

网关在平台下发名单之前不会连锁，所以**端到端联调必须有以太网和平台**。

## 4. 只有一块 DK 时能验证什么

**当门锁原型**（不需要任何外设）：

1. 烧录、`sim 1 1 1`、`save`，串口应打印绑定的 gw-1-1，LED4 熄灭。
2. 手机 nRF Connect 扫描：看不到锁名字是正常的（广播里只有厂商数据），按厂商数据过滤 Company ID `0xFFFF`：启动后前 30 s 每 100 ms 一个广播，之后 1 s，5 分钟后 2 s。
3. 网关不在时手机连不上（只许白名单里的网关连）；**按一下按键 3** 后 30 s 内手机可以连接，能看到 SLB 服务 `5a1b0001-8f2c-4b6e-9d3a-6c0e5b7a1f00` 和四个特征（RX、TX、PHONE_RX、PHONE_TX），订阅 PHONE_TX 后会收到 18 字节的挑战。
4. 串口 `card 01020304` → 拒绝（LED4 长闪），因为还没有平台下发凭证；这验证了本地开门判定在跑。

这块 DK 当网关时能验证什么，见 [../gateway/nrf52840-dk.md](../gateway/nrf52840-dk.md) 第 6 节。

## 5. RAM 与 Flash

| 区域 | pca10056 |
| --- | --- |
| SoftDevice S140 | Flash 0x00000–0x26FFF；同一块板在网关和门锁之间切换不用重烧 SoftDevice |
| 应用 Flash | 从 0x27000 开始（`lock_pca10056.ld`） |
| 应用 RAM | 从 0x20006000 开始（SoftDevice 预留 24 KB，2 条外设连接足够）；静态占用约 52 KB（1000 条凭证 + 128 条日志 + 上行队列），栈 8 KB |
| FDS | 3 页：身份、帧计数器上界、空中改过的绑定 |

启动日志打印 `SoftDevice needs app RAM to start at …` 并停住时，把 `lock_pca10056.ld` 的 `ORIGIN` 改成打印的值，再设 `LENGTH = 0x20040000 - ORIGIN`。

## 6. 已验证与未验证

- 已验证：门锁原型用 Cortex-M4 编译器加 `-Wall -Wextra -Werror` 对两块板都编译通过（`firmware/tools/nrf52_check.sh`，SDK 头文件为桩），未定义符号只剩 SDK 和 C 库函数；它跑的门锁逻辑和协议库与 PC 单元测试、160 把虚拟锁的端到端模拟是同一份代码。
- **还没验证**：还没用真实 nRF5 SDK 编译链接，也还没上板。第一次 `make` 如果报 SDK 相关的小错误，改 `port/nrf52` 即可。

## 7. 故障排查

| 现象 | 排查 |
| --- | --- |
| 编译、烧录、串口问题 | 和网关相同，见 [../gateway/nrf52840-dk.md](../gateway/nrf52840-dk.md) 第 15 节 |
| 启动就 `fatal error … restarting` | 没烧 SoftDevice，或烧的是 S132（nRF52840 必须 S140）；`make nrfutil_erase` 后重烧 SoftDevice + 固件 |
| 门锁 LED4 常亮 | 没有绑定：`sim …` 后要 `save` |
| 门锁一直广播、网关不连 | 网关 `status`：locks 是否 > 0（平台下发了名单）、时间是否同步、rejected adverts 是否在涨（锁和平台的 EUI/K_link 不一致，比如锁用 `sim 1 1 1` 而平台不是 1 号楼） |
| 电机不转 | 先用 `motor engage` 单独测。检查电池盒开关、VM 有没有 6 V、电池盒负极和 DK 的 GND 是否接在一起、SLP 是否为高电平（或者模块上的跳线是否插着） |
| 喇叭没声音 | 用 `voice 1` 单独测。检查 TF 卡里有没有 `MP3/0001.mp3`、DFPlayer 是否接的 5V、RX 是否接在 P1.04 上；有些仿制模块要等 3 s 才响应。nRF52 DK 不支持语音 |
| 门磁没反应 | 串口应该打印过 `door sensor connected (closed)`：磁铁贴近门磁时 P1.05 应读到低电平。用万用表量门磁两根线，磁铁靠近时应该导通 |
| 门锁 `connection from … refused` | 连上来的地址不在绑定里：网关没用 `sim 1 1`（地址不是 00:00:00:00:01:01），或用了 `bleaddr auto` 而锁 `bind … demo` |
| 连上马上断、网关 `CCCD write failed` | 门锁固件 SoftDevice 版本不对或 GATT 表被改过：`make nrfutil_erase` 后重新烧录 |
| 网关报 `frame from … failed link MIC` | 两边密钥不同：门锁和平台都用演示密钥时不会出现，手工输入密钥时核对 `klink` |

