# 量产写号、平台导入与扫码安装（纯蓝牙版）

所有网关烧录同一个固件，所有门锁也烧录同一个固件。每台设备的身份（EUI、密钥、租户、broker 等）在产线上通过串口写进 flash，写完后自动生成平台的导入文件和二维码标签。现场安装时，师傅只需扫码并选择房间或位置。门锁由哪台网关负责，由平台根据网关上报的信号强度自动分配。

```
 工厂                               学校平台                                 现场
 ─────                              ─────────                                ─────
 platform importkey ──import.pub──▶ 写号工具（tools/provision/slprov.py）
 （私钥留在平台）                    逐台：devid → 生成密钥 → 写入 → save
                                     → 重启后回读 info / kcv 校验
                                     → 导入文件 batch.csv（密钥已加密）
                                     → 标签 labels.html（二维码只含 EUI）
 batch.csv ───────────────────────▶ 控制台导入（/api/fleet/import）
                                                                             扫网关标签 → 选楼栋/楼层/位置
                                                                             扫门锁标签 → 选房间
                                     网关上报未绑定门锁的 RSSI ◀──────────── 门锁装电池后进入安装模式并广播
                                     选主/备网关 → 下发 down/gw 名单
                                     门锁连上网关 → 下发绑定 CONFIG ────────▶ 门锁保存绑定，状态变为“已绑定”
```

## 1. 平台准备（每所学校一次）

```sh
cd platform
go run ./cmd/platform importkey -out /srv/smartlock/keys
#  import.key  私钥，权限 0600，只放在平台上
#  import.pub  公钥，发给工厂（可以公开）
go run ./cmd/platform -tenant school-a -fleet /srv/smartlock/fleet \
   -import-key /srv/smartlock/keys/import.key -install-token <安装口令> ...
```

- `-fleet DIR`：设备库目录。`fleet.json` 保存设备、位置、分配和**加密后的密钥**；`kek` 是加密这些密钥的主密钥（首次启动时自动生成，权限 0600），两者都要备份，且分开存放。
- `-install-token`：安装页面和 `/api/fleet/*` 接口需要的口令（请求头 `X-Install-Token`）。控制台本身没有登录功能，生产环境还要在前面加 HTTPS 和登录认证。

## 2. 产线写号

```sh
pip install -r tools/provision/requirements.txt
# 网关（nRF52840 + W5500），按订单（学校）写 tenant 和 broker
python3 tools/provision/slprov.py gateway --port /dev/ttyACM0 --pubkey import.pub \
    --out school-a-gw.csv --labels school-a-gw.html \
    --tenant school-a --broker 10.0.0.5:1883 --ntp 10.0.0.5 --mqtt-random --model GW-BLE-1 --batch PO-2026-12 --loop
# 门锁（门锁协议规定的产测串口）
python3 tools/provision/slprov.py lock --port /dev/ttyACM1 --pubkey import.pub \
    --out school-a-lock.csv --labels school-a-lock.html --model SL-54 --batch PO-2026-12 --loop
```

`--loop`：写完一台后按回车接着写下一台。每台设备的流程：

1. `info`：确认设备类型（网关还是门锁）。已写过号的设备会被拒绝，需要重写时加 `--force`。
2. `devid`：读取芯片唯一 ID（nRF52840 的 FICR DEVICEID）作为 EUI。网关还会报告门锁白名单要用的 BLE 地址（芯片默认的 random static 地址）。
3. 生成随机密钥：网关是 `K_wrap`（以及选用 `--mqtt-random` 时的 MQTT 密码），门锁是 `K_link` 和 `K_app`。写入 id、tenant、eui、broker 等参数。
4. `kcv` 回读密钥校验值，即 `AES-128(key, 16×00)` 的前 3 字节。设备从不回读或打印密钥明文。
5. `save` 后设备重启，再次执行 `info`（应为 `prov=1`）和 `kcv`，确认已写入 flash。
6. 全部通过后才把这一行追加到导入文件（写完立即 fsync），并更新标签页。

如何保护密钥：

- 密钥明文只存在于写号程序的内存和到设备的串口线上，不写进日志，屏幕只显示 EUI。
- 导入文件的 `secret` 列用平台导入公钥加密，算法是 X25519 + HKDF-SHA256 + AES-256-GCM，附加数据绑定设备类型和 EUI。文件丢失不会泄露密钥，工厂自己也解不开；把某一行的密文挪到别的 EUI 上，平台会拒绝导入。
- 平台导入后，用设备库的 KEK（AES-256-GCM）重新加密密钥再存盘。

导入文件格式（CSV）：

| 列 | 说明 |
| --- | --- |
| kind | `gateway` / `lock` |
| eui | 16 位十六进制 |
| model, hw, fw, batch, created_at | 型号、硬件版本、固件版本（来自 `info`）、批次、写号时间 |
| id, tenant | 网关：MQTT id（`gw-<eui>`），学校 |
| ble_addr, addr_type | 网关：BLE 地址（高位在前，12 位十六进制）、`public` / `random` |
| secret | base64(临时公钥 32 字节 \| nonce 12 字节 \| 密文+tag)，明文是 `{"k_link","k_app"}` 或 `{"k_wrap","mqtt_pass"}` |

标签：二维码内容为 `SL1:L:<eui>`（门锁）或 `SL1:G:<eui>`（网关），不含任何密钥。标签页是 HTML，可直接打印。之后要重新生成标签，执行 `slprov.py labels --in x.csv --html x.html`。

### 网关串口写号命令（firmware/gateway/port/nrf52/cli.c）

| 命令 | 回答 |
| --- | --- |
| `info` | `info role=gateway fw=<ver> id=<id\|-> eui=<16hex\|-> prov=0\|1` |
| `devid` | `devid <16hex> addr <12hex> type public\|random` |
| `kcv` | `kcv kwrap=<6hex>` |
| `id` `tenant` `eui` `kwrap` `broker` `ntp` `dhcp`/`ip` `mqtt` `bleaddr auto` `maxconns` `save` | 与以前相同，见 [nrf52840-dk.md](gateway/nrf52840-dk.md) |

门锁的产测串口命令（`info`、`devid`、`eui`、`klink`、`kapp`、`kcv`、`save`）由门锁协议文档定义，门锁固件按该文档实现。

## 3. 导入平台

控制台接口：`POST /api/fleet/import`，请求体可以直接放 CSV，也可以用 multipart 表单的 `file` 字段上传。

```sh
curl -H 'X-Install-Token: <口令>' --data-binary @school-a-gw.csv  http://平台:8080/api/fleet/import
curl -H 'X-Install-Token: <口令>' --data-binary @school-a-lock.csv http://平台:8080/api/fleet/import
# {"added":120,"skipped":0,"errors":[...]}
```

- 出错的行会单独列出并跳过，其余行照常导入。常见错误：tenant 不是本校、用了别的平台的公钥、密文被改动。
- 同一个文件重复导入时，已导入的行计入 `skipped`。如果同一 EUI 换了一组密钥（重新写号），平台会拒绝，需要先执行 `DELETE /api/fleet/devices/<eui>` 删除旧记录，防止旧密钥被悄悄替换。
- 导入时平台为每台网关生成组播密钥 `K_grp`（link 和 app 各一把）。

## 4. 现场安装

**先装网关**。在运维网页的“网关”里填编号、楼栋、楼层和位置序号（从楼梯口起编 1、2…），或者用手机打开 `https://平台/install.html` 登记。网关通电联网后就会开始听附近的门锁。

**再装门锁**，用小程序“我是安装维修人员”（以 `-iot` 运行的平台）：

1. 首次使用输入管理员发放的工作密钥。
2. 选“安装门锁”，填楼栋、楼层和房间。楼栋和楼层会记住，同一层只需改房间号。
3. 短按门内设置键，点“按设置键找锁”。手机按信号强弱逐把询问，被选中的锁会响一声并亮绿灯。
4. 是这把就点“是这把”，不是就点“不是”，手机会换下一把。确认后平台才登记房间，网关随后自动完成绑定，可以接着装下一把。

附近有几把锁都按过设置键也不会装错，已经登记过房间的锁不会再被选中。没有网关的房间打开“只用手机开门”，手机会接着完成激活。

手机蓝牙用不了时，才用 `install.html` 手工输入主板编号登记。手工登记没有现场核验，要核对编号。门锁标签不再是必需品，只在仓库盘点和手工登记时有用。

### 备用主板

备用主板和整锁走同样的写号、导入流程，导入后在“库存与固件”里显示为可用主板，不用事先指定给哪个房间。更换步骤见 [iot.md 的维修部分](iot.md#维修更换主板外壳和前面板)。

## 5. 自动分配主备网关与绑定

1. **安装模式**：还没有绑定的门锁会持续广播，flags 中带 `UNBOUND`，不设白名单。广播间隔为上电或按键后 30 分钟内每 1 s 一次，之后每 5 s 一次。具体行为见门锁协议文档。
2. **RSSI 上报**：网关听到未绑定门锁的广播后发布 `up/link {"state":"unbound","rssi":…}`，每把锁每 30 s 最多一次。这类上报没有经过校验，只作为分配参考；真正的绑定需要门锁的 K_link。
3. **分配规则**（`platform/internal/fleet`）：在同一栋楼已安装的网关中，先按最近 24 h 内实测的 RSSI 从强到弱排序，弱于 -90 dBm 的排在后面；没有实测值的网关按楼层距离估算。每台网关最多担任 20 把锁的主网关（`-iot` 运行时是 13 把，留出 7 条连接给邻近网关断电时接管），名单（主 + 备）最多 30 条（nRF52840 网关的上限）。在不超过这两个上限的前提下，取第一名作为主网关、第二名作为备网关。门锁绑定之前，新的 RSSI 会让平台重新分配，只要分配结果变化，平台就重新下发两台网关的 `down/gw`（保留消息，版本号只增不减）。
4. **门锁连上网关**：名单里有这把锁的网关（主网关或备网关都可以）一听到它的未绑定广播就会去连接。`AUTH_RSP` 帧头带网关 EUI（SRC=LONG），门锁据此用 K_link 校验，校验通过说明平台确实把它分给了这台网关。
5. **下发绑定**：平台收到 `up/link up` 后，经这台网关下发两条用 K_app 端到端加密的 CONFIG（P2 管理指令，门锁离线时挂起，上线后补发）：
   - 第 1 条：`CFG_BLE_GW` × 2（主网关和备网关）＋当前网关的 `CFG_BLE_GRP`；
   - 第 2 条：另一台网关的 `CFG_BLE_GRP`。
   两条都返回 OK 后，平台把门锁标为“已绑定”。之后门锁只接受白名单里的网关，RSSI 不再改变它的分配。
6. **手动调整**：`POST /api/fleet/assign {"lock":"<eui>","primary":"gw-…","backup":"gw-…"}` 设置后会固定下来，RSSI 不再改动；改回自动分配用 `{"lock":"<eui>","auto":true}`。已绑定的门锁换网关时，旧网关会继续保留它在名单上，直到门锁确认新的绑定，这样换网关过程中门锁始终可达。

设备状态：网关是 `registered`（已入库）→ `installed`（已安装）。门锁是 `registered` → `installed`（已登记房间，等待网关）→ `assigned`（已在网关名单上，等待门锁连上）→ `binding`（绑定指令已下发）→ `bound`（已绑定）。

查询接口：`GET /api/fleet?kind=lock&building=3`，`GET /api/fleet/devices/<eui>`（返回中含各网关上报的 RSSI）。

## 6. 代码位置

| 内容 | 位置 |
| --- | --- |
| 写号工具、模拟设备、测试 | `tools/provision/`（`python3 -m unittest test_slprov`） |
| 网关写号命令 | `firmware/gateway/port/nrf52/cli.c` |
| 网关：连接未绑定门锁、AUTH_RSP 带网关 EUI、上报 unbound RSSI | `firmware/gateway/core/gw.c`（C 网关）、`gateway/internal/blegw`（Go 网关） |
| 安装模式与 `CFG_BLE_GRP` 的门锁参考实现 | `firmware/lock/ble/ble_link.c`、`ble_node.c`，测试 `firmware/lock/tests/test_ble.c`（模拟器用；量产门锁以门锁协议文档为准） |
| 设备库、导入、分配、名单、绑定消息 | `platform/internal/fleet` |
| 控制台接口、安装页 | `platform/internal/console/fleet_http.go`、`static/install.html` |
