# 独立 IoT 平台

IoT 平台可以单独部署和使用，不依赖宿管平台。它只管门锁和网关：安装、绑定、下发、记录、远程控制、维修和升级。人员、分房、入住退宿和“谁有权开哪扇门”由宿管平台或第三方负责，他们通过本文的接口对接。本轮不包含宿管平台和第三方适配。

## 边界

```text
宿管平台 / 第三方 ── partner 密钥 ── /iot/v1/* ───┐
运维网页、运维系统 ── operator 密钥 ── /、/iot/v1/*、/api/fleet ─┼─ IoT 平台 ── 内网 MQTT ── 网关 ── BLE ── 门锁
安装维修人员的小程序 ── 个人密钥 ── /mobile/v1/staff/* ─┘
住户小程序 ── 微信登录或一次性票据 ── /mobile/v1/* ；开门时手机与门锁蓝牙直连
```

平台里没有姓名、学号和床位，只有对方给的数字用户号（1 至 4294967295）、位置和有效期。启用微信登录后，还会保存用户号与该小程序内微信标识（openid）的对应关系。对方只需要做三件事：提交授权变更、读取事件、需要时下远程指令。

| 角色 | 给谁 | 能做什么 |
| --- | --- | --- |
| `partner` | 宿管平台、第三方，每家一把 | 授权、票据、事件、设备状态、远程开门、整栋控制 |
| `operator` | 运维管理员 | 以上全部，加上库存、网关、参数、升级、密钥和审计 |
| `technician` | 维修人员，每人一把 | 在小程序里安装、更换主板和前面板、巡检、激活、拆除 |
| `installer` | 安装人员，每人一把 | 在小程序里安装、巡检、激活；在手工登记页登记设备 |

环境变量 `SL_IOT_TOKEN`、`SL_OPS_TOKEN` 是最初的 partner 和 operator 密钥。其余密钥在运维网页“密钥与审计”里发放，只显示一次，平台只存摘要，停用立即生效。请求头统一为 `Authorization: Bearer <密钥>`。所有修改操作都记入审计。

门锁有两种模式，同一栋楼可以混用：

- **网关联机**：门卡、密码、指纹和人脸的编号经网关下发，门锁本地判断，断网也能开。指纹、人脸只下发模块内的模板编号，不传生物数据。
- **仅手机**：没有网关，住户用手机蓝牙开门。没有实时状态和远程控制，批量授权只能发手机授权（`phone`）。换电后如果时间丢失，或者时钟走快，住户开门时手机会自动从平台取一次签名时间给门锁校时，再开门；这一次手机需要能连上平台。

## 本地启动

在仓库根目录执行。Go 1.24 及以上。示例把数据保存在用户目录，首建时将公钥交给写号工位，私钥和 KEK 留在校内。换机须完整迁移，勿删除重建或把旧快照直接覆盖正在使用的计数器。

```sh
umask 077
export SL_DATA="$HOME/.smartlock/school-a"
mkdir -p "$SL_DATA"
(cd platform && go build -o "$SL_DATA/platform" ./cmd/platform)
# 只在第一次生成导入密钥
"$SL_DATA/platform" importkey -out "$SL_DATA"

# 首次本机联调可临时生成两把不同的随机令牌，正式试点由校内机密管理系统注入
export SL_IOT_TOKEN="$(openssl rand -hex 32)"
export SL_OPS_TOKEN="$(openssl rand -hex 32)"
export SL_URL=http://127.0.0.1:8080
"$SL_DATA/platform" -iot -tenant school-a -fleet "$SL_DATA" \
  -import-key "$SL_DATA/import.key" -http 127.0.0.1:8080 -mqtt ""
```

网页标题默认显示 `-tenant`，加 `-site "示例大学"` 可以显示学校名称。

以上命令启动无网关服务。联机或混合楼栋给进程设置 `SL_MQTT_USER`、`SL_MQTT_PASSWORD`，把末尾替换为 `-mqtt tcp://127.0.0.1:1883`，指向同机受管 Broker。网关填入该 Broker 的校内地址。网关身份与平台的租户、设备 ID、写号文件必须一致。实际部署给每台网关分配单独的 MQTT 凭据和主题权限，只允许发布自己的 `sl/v1/school-a/{gateway}/up/#` 和订阅自己的 `down/#`。平台使用固定的 MQTT 客户端名并保留会话，平台停机时 Broker 会代存网关上报，Mosquitto 请设置 `persistence true` 和足够的 `max_queued_messages`。设备侧现有 TCP 传输仍需隔离，校内交换机使用受控 VLAN。平台需要独立的内网时间源。

`-iot` 默认只监听回环，要求两种服务端令牌不同且各至少 32 字符。未启用旧控制台、匿名钥匙接口、模拟身份和内置匿名 Broker。校园 HTTPS 反向代理只向手机开放 `/mobile/v1/`，其余接口和运维网页限制在授权后端网络。配置受信任证书、校园 DNS、微信业务域名、访问速率与日志脱敏。学生在校园网外如果没有受控接入路径，无法新领钥匙。不要直接暴露旧演示端口。

### 启用微信登录

```sh
export SL_WX_APPID=wx…      # 小程序 AppID
export SL_WX_SECRET=…       # AppSecret，只放在服务器，不能写进小程序
```

两项都不设置就是关闭，小程序只能用一次性码，并应把 `config.js` 的 `campusLogin` 改为 `false`。平台服务器要能访问 `https://api.weixin.qq.com`，只在登录时使用；这条出口不通时登录会失败，已领到的钥匙在有效期内仍能开门。已有绑定后不能直接换 AppID，因为微信标识会全部改变，平台会拒绝启动。

## 安装与绑定

1. 在运维网页“楼栋”里新增楼栋，填校区、楼层和房间，见[校区、楼栋和房间](#校区楼栋和房间)。
2. 在“库存与固件”导入工厂的加密清单，见[出厂流程](manufacturing.md)。
3. 在“网关”里登记网关的楼栋和楼层。
4. 安装人员在小程序选房间，短按门内设置键，点“按设置键找锁”。被选中的锁响一声，确认是这扇门后登记，见[现场安装](manufacturing.md#4-现场安装)。
5. 附近网关听到未绑定的门锁后自动选出主网关和备网关并完成绑定，不需要人操作。先装锁后装网关也可以。

`-iot` 运行时每台网关最多主管 13 把锁，留出 7 条连接，邻近网关断电时接管。

工厂的体验模式允许任意卡开门，所以没有网关的房间必须在现场用手机激活后才能交付。

对应的接口（小程序已经实现）：`GET staff/me`、`GET staff/rooms`、`GET staff/buildings`、`POST staff/boards`（手机听到的主板是否在库存里）、`POST staff/field`（取现场核验的随机数）、`POST staff/install`、`POST staff/locks/{锁号}/work-orders`、`POST staff/locks/{锁号}/panel-replaced`，都在 `/mobile/v1/` 下。核验方法见[锁协议 11.7](ble/lock-protocol.md#117-现场核验-fieldv12按设置键找锁)。

### 校区、楼栋和房间

一个平台对应一所学校或园区，下面依次是校区、楼栋、楼层、房间和门锁。校区可以不填。不同校区可以有同名的楼栋，一栋楼内房间号不能重复。

每栋楼有一个**对接编号**，就是所有接口里的 `building`。新增时由“校区 楼栋名”组成，例如 `东校区 1号楼`，没有校区时就是楼栋名。以后改校区或改名，编号都不变，宿管平台不用跟着改。

有了楼栋清单，登记门锁时只接受清单里的楼层和房间，登记网关时只接受清单里的楼栋，手写错字不会多出一栋楼。

从旧版本升级不需要迁移数据：以前登记过的楼栋会自动出现，编号不变，门锁和授权照常使用。在网页点“补全校区和房间”填好清单即可。补全之前，这些楼栋仍可手工填写房间。房间已装锁时不能从清单去掉；安装时填错的楼层会按清单改正。升级并建了清单后，不要再退回旧版本，否则清单会丢失。

| 接口 | 说明 |
| --- | --- |
| `GET /iot/v1/buildings` | 全部楼栋：`building`、`campus`、`name`、`floors`；`listed` 为 `false` 表示还没补全。partner 和 operator 都能读 |
| `POST /iot/v1/buildings` | 新增，仅限 operator。`{"campus":"东校区","name":"1号楼","floors":[{"floor":1,"rooms":["101","102"]}]}`，一栋最多 1000 间 |
| `PUT /iot/v1/buildings/{对接编号}` | 修改，内容同上，整份替换 |
| `DELETE /iot/v1/buildings/{对接编号}` | 删除没有门锁和网关的楼栋 |

编号里有中文和空格，放进网址时要做 URL 编码。

## 对接一：授权变更

```sh
curl -fsS -H "Authorization: Bearer $SL_IOT_TOKEN" -H 'Content-Type: application/json' \
  -H 'Idempotency-Key: 2027-autumn-0001' "$SL_URL/iot/v1/access" -d '{"items":[
    {"building":"3","room":"201","action":"grant","user_id":45,"kind":"card","uid":"aabbccdd","valid_to":"2035-07-01T12:00:00+08:00"},
    {"building":"3","room":"201","action":"grant","user_id":45,"kind":"password","pin":"483920","valid_to":"2035-07-01T12:00:00+08:00"},
    {"lock":"5a00000000010102","action":"revoke_user","user_id":46}]}'
# 202 {"job_id":12,"total":3}
curl -fsS -H "Authorization: Bearer $SL_IOT_TOKEN" "$SL_URL/iot/v1/jobs/12"
```

- 一次最多 5000 条。门锁用 `lock`，或用 `building` 加 `room` 指定。
- `grant` 增加一个凭证：`card` 填 `uid`（4、7、10 字节十六进制），`password` 填 `pin`（6 至 10 位数字），`fingerprint` 和 `face` 填 `index`（0 至 65535），`phone` 是手机开门授权，只有可选的 `role`。`valid_to` 必填，带时区。
- `revoke` 删除一个凭证，填写与发放时相同的 kind 和内容。`revoke_user` 删除该用户在这把锁上的全部凭证，并作废他的手机授权、手机会话和未使用的票据。
- 整份名单要么全部接受，要么一条都不接受。有错误时返回 400，`items` 逐条说明原因。
- 每次提交必须带 `Idempotency-Key`（最多 96 字符）。没收到回答就用同一个编号原样重发，不会重复执行；内容不同会返回 409。

返回 202 表示已经存盘，之后由平台负责送达，**对方不需要重试**。门锁离线几天、平台重启，都会继续下发。每条变更的状态：

| state | 含义 |
| --- | --- |
| `pending` | 等门锁上线，或等同一用户的前一条完成 |
| `sent` | 已发出，等门锁确认 |
| `ok` | 门锁已确认生效 |
| `rejected` | 门锁拒绝，`lock_result` 是原因，例如存储已满 |
| `superseded` | 被更新的变更代替，不再下发 |
| `expired` | 到了有效期还没送达 |
| `canceled` | 门锁已拆除或更换 |

同一把锁上涉及同一用户或同一凭证的变更严格按提交顺序执行，删除优先发出，所以退宿之后旧授权不会再生效。任务的 `done` 表示全部有了结果，`ok` 表示全部成功。`phone` 不需要写进门锁，提交后立即是 `ok`，`lock_result` 为 `NOTHING_TO_SEND`。`GET /iot/v1/jobs/{id}` 默认只列未确认的条目，加 `?all=1` 列出全部。单把锁也可以用 `POST /iot/v1/locks/{锁号}/credentials`，内容是一条变更，同样返回 `job_id`。

`GET /iot/v1/locks/{锁号}/access` 返回平台记录的授权名单，用来对账。密码和完整卡号不会返回。

## 对接二：读取事件

```sh
curl -fsS -H "Authorization: Bearer $SL_IOT_TOKEN" "$SL_URL/iot/v1/events?after=1520&limit=500&wait=30"
# {"events":[{"seq":1521,"at":"…","occurred_at":"…","type":"access","lock":"…","building":"3","room":"201",
#   "user_id":45,"kind":"card","result":"OK","lock_log_seq":318}],"next":1521,"oldest":1,"more":false}
```

保存返回的 `next`，下次作为 `after` 传入，就不会漏也不会重。没有新事件时 `wait` 最多等 30 秒，所以能做到几乎实时，平台也不需要知道对方的地址。可以加 `lock`、`type` 过滤。如果自己保存的位置比 `oldest` 还早，说明停得太久，早期事件已经按保留天数清理。

| type | result | 说明 |
| --- | --- | --- |
| `access` | `OK`、`DENIED`、`EXPIRED` 等 | 开门记录，`kind` 是凭证类型，远程开门为 `remote`。`detail.late` 表示门锁断线期间的补传 |
| `alarm` | `tamper`、`duress`、`door_left_open`、`wrong_attempts` 等 | 告警 |
| `door` | `open`、`closed` | 门状态和室内反锁 |
| `battery` | `normal`、`low`、`critical` | 电量 |
| `unlock_request` | | 门外按了呼叫键 |
| `access_change` | 上表的最终状态 | 一条授权变更有了结果，`detail.job_id` 对应任务 |
| `lock_link`、`gateway` | `online`、`offline` | 连接状态 |
| `device` | `installed`、`bound`、`board_replaced`、`panel_replaced`、`removed` | 设备变化 |
| `building` | `emergency-open`、`lockdown`、`release` | 有人执行了整栋控制 |

`occurred_at` 是门锁时间，`at` 是平台存盘时间。有的门锁自己也会记录远程开门，这时同一次会有两条，其中一条带 `lock_log_seq`。

## 住户用微信开门

绑定微信只说明“这是谁”，能开哪扇门由 `phone` 授权决定，两件事分开做，先后不限。

1. 住户在小程序点微信登录。第一次会显示 12 位绑定码，5 分钟内有效。
2. 工作人员核对本人身份后，在运维网页“微信与工单”里填用户号和绑定码。运维系统也可以用 `POST /iot/v1/bindings`，内容为 `{"user_id":45,"binding_code":"…"}`。
3. 住户重新登录，就能看到自己有权限的房间，选中后碰一下键盘、点开门。

手机授权和门卡用同一个接口提交：

```json
{"building":"3","room":"201","action":"grant","user_id":45,"kind":"phone","role":"student","valid_to":"2035-07-01T12:00:00+08:00"}
```

授权存盘，平台重启和更换主板后仍然有效。`revoke_user` 或对应的 `revoke` 会收回。手机换微信号时，先在“已绑定的人员”里解除，再重新绑定。登录状态保留 12 小时，平台重启后要重新登录。

| 接口（operator） | 说明 |
| --- | --- |
| `GET /iot/v1/bindings` | 已绑定的用户号、时间和经办人，不返回微信标识 |
| `POST /iot/v1/bindings` | 用绑定码绑定 |
| `DELETE /iot/v1/bindings/{用户}` | 解除绑定，并退出该用户的登录 |

## 对接三：远程控制和手机票据

| 接口 | 说明 |
| --- | --- |
| `POST /iot/v1/locks/{锁号}/unlock` | `{"user_id":45}`，返回 `msg_id` 和门锁当前是否在线 |
| `GET /iot/v1/commands/{msg_id}` | `status` 为 `executed` 且 `result` 为 `OK` 才是真的开了 |
| `POST /iot/v1/buildings/{楼栋}/{动作}` | `emergency-open` 紧急全开、`lockdown` 封锁、`release` 解除。逐把锁下发，返回 `operation_id` 和没有网关的房间 |
| `GET /iot/v1/operations/{id}` | 已确认数量和未确认的房间，未确认的要派人到场 |
| `POST /iot/v1/locks/{锁号}/tickets` | 住户手机钥匙的一次性票据，`{"user_id":45,"valid_to":"…"}` |
| `DELETE /iot/v1/locks/{锁号}/users/{用户}/phone` | 收回该用户在这把锁上的手机授权和手机会话，门卡等其他凭证保留 |
| `GET /iot/v1/locks`、`/iot/v1/gateways` | 设备状态、电量、未下发数量，可加 `?building=` |

远程指令 30 秒没送到就作废，平台**不会**补发，避免很久以后门突然打开。这和授权变更相反。平台重启后，未完成指令的查询会返回 404，按没有执行处理并核对现场。

票据的 `redeem_by` 最迟 2 分钟。`role` 可选 `student`、`user`、`teacher`、`warden`，只决定手机会话和离线钥匙时长的上限，默认 `student`（会话 7 天，离线钥匙 15 分钟）。`session_s`、`key_s` 可以再缩短。票据不含姓名，被别人先扫走就等于转移授权，应由登录后的后台只展示给本人。住户退宿后，已领到的离线钥匙最长还能用一个离线钥匙时长。

## 维修：更换主板、外壳和前面板

绑定关系跟着主板走，不需要整套更换：

| 换了什么 | 平台要做什么 | 住户 |
| --- | --- | --- |
| 外壳、锁体、电池盒 | 不用操作 | 不受影响 |
| 只换主板 | 小程序“更换主板”，保留“前面板继续用旧的” | 门卡、密码、指纹、人脸授权自动补发，不用重录 |
| 主板和前面板 | 小程序“更换主板”，关闭“前面板继续用旧的” | 门卡、密码自动补发，指纹和人脸重新录入 |
| 只换前面板 | 小程序“更换前面板”，或运维网页里操作 | 指纹和人脸重新录入 |

自动补发保留原来的有效期，手机授权（`phone`）也会转到新主板，住户重新选一次房间即可。用一次性票据领到的钥匙不迁移，需要重新领码。指纹、人脸能否留用取决于模板存在前面板的模块里，选用模块时要确认。

**旧主板还能工作**：维修人员选房间，先按新主板的设置键核验，再按旧主板的设置键清除并解绑，最后激活新主板。清除后的旧主板会回到体验模式，任何卡都能开门，所以要先拆下来。

**旧主板已经坏了**：打开“旧主板已经坏了”，填写故障原因，只核验新主板，房间立即转过去。旧主板标为“已停用”，不能再装到任何房间；修好以后要先清除才能重新入库。坏主板的存储芯片里可能还有旧凭证，报废时请物理销毁。

备用主板不用提前指定，库存里任何一块都可以，见[备用主板](manufacturing.md#备用主板)。手机中途断线时重新操作即可，已经确认的步骤不会重复执行。

运维系统也可以用 `POST /iot/v1/locks/{锁号}/work-orders` 签发一次性工单给没有工作密钥的人，返回的 `ticket` 编成二维码由小程序扫描。`action` 为 `inspect`、`activate`、`unbind`、`replace` 或 `sync`。`replace` 可加 `old_dead`、`reason`、`keep_panel` 和限定备件的 `replacement` 或 `spares`。`sync` 带 1 至 8 条 `grants`，在现场核验后补发。

已经绑定微信的维修人员不需要扫码：请求里加 `"assign":true`，工单直接派给 `user_id`，对方登录小程序就能看到，只能处理这一扇门。默认 2 小时内有效，可用 `until` 改，最长 24 小时。同一把锁同时只能有一张未完成的派工单。`GET /iot/v1/orders` 查看，`DELETE /iot/v1/orders/{id}` 撤销，仅限 operator。

## 运维网页

用浏览器打开平台根地址，输入 operator 密钥。首页按校区列出每栋楼，点楼栋看每层每间房的状态，点房间可以开门、授权和维护，也在这里新增楼栋和整栋控制。其余页面可以查看离线和低电量的门锁、批量授权、发手机开门授权、绑定微信、派工单、查记录、登记网关、导入库存、升级固件、发放密钥和看审计。密钥只保留到关闭浏览器标签页。页面本身没有数据，未登录看不到任何内容。

## 命令行工具

[iotctl.py](../tools/iot/iotctl.py) 用同样的 `SL_URL` 和密钥，适合没有宿管前端时联调。二维码依赖 `qrcode>=7.4`。

```sh
python3 tools/iot/iotctl.py batch tools/iot/example.csv            # 只检查格式
python3 tools/iot/iotctl.py batch campus.csv --apply --wait 60     # 提交并等门锁确认
python3 tools/iot/iotctl.py ticket open "$LOCK" 45 --until 2035-07-01T12:00:00+08:00
python3 tools/iot/iotctl.py ticket inspect "$LOCK" 9001
python3 tools/iot/iotctl.py ticket replace "$LOCK" 9001 --dead 进水 --keep-panel
```

手机授权的 `kind` 填 `phone`，`uid` 和 `index` 留空，角色固定为学生，其他角色在运维网页里发。

每行输出一个结果。`pending` 表示门锁还没确认，平台会继续下发；用同一份名单再运行一次就会接着查询，不会重复下发。

## 数据与备份

数据目录里有三样东西，缺一不可：`fleet.json`（设备台账和加密后的密钥）、`kek`（主密钥）、`iot.db`（授权队列、授权名单、微信绑定、事件、审计、访问密钥）。卡号和密码在 `iot.db` 里加密保存，密钥由 `kek` 派生。

- 备份时停止平台后整个目录一起复制，或者用存储的一致性快照。`kek` 另外分开保管一份。
- 不要把旧快照恢复到仍在使用的环境，指令计数器回退会让门锁拒绝新指令。
- 事件、审计和已完成的任务默认保留 180 天，用 `-keep-days` 修改，0 表示永久保留。
- 一个数据目录只能运行一个平台进程，暂不支持多实例。
- 重启后需要重新做的：微信重新登录，一次性票据重新领取，未完成的派工单重新派，固件文件重新上传。其他内容都会保留。

## 试点关卡

1. 运行 `scripts/test-access.sh`，用实际 Go 签发、JS 蓝牙客户端和 C 锁协议测试激活、开门、巡检和解绑，模拟微信传输。主机楼栋测试另用 `GW_IMPL=c LOCKS_PER_GW=10 scripts/blesim.sh`，另开终端执行 `(cd platform && go run ./cmd/bledemo -locks-per-gw 10 all)`。该楼栋仿真使用模拟平台，不能替代真实 Broker 与设备联调。
2. 先用一间空房分别测试仅手机和联网。核对错误锁号、越权、重复领码、退宿、换电、断网、异步回执重传、旧锁退出、新锁重新发卡和主备接管。用实际 iOS 和 Android 微信确认随机数、扫码、MTU、订阅顺序。逐项记录锁实物状态。
3. 扩展到一层楼前核对 [网关容量及样板](../hardware/gateway/README.md)。仅手机模式重点验证时钟保持、校时恢复和开门记录容量。联机模式测试交换机断电和同一批指令重连补发。主备自动分配仍需人工核对故障负载，不能以设备名单长度推算并发能力。
4. 全校投用前补齐学校统一身份、密钥托管和轮换、设备侧传输保护、签名升级和灾备恢复演练。

## 验证范围

`scripts/iot-e2e.sh` 用真实的平台、MQTT 和网关程序，加上运行真实门锁固件的虚拟门锁，只通过本文的接口完成导入、绑定、批量授权、同时远程开门、整栋控制、网关断电和平台强制终止后重启，CI 每次都会运行。

2026-12-25 在一台电脑上的结果：

| 项目 | 104 把锁、8 台网关 | 416 把锁、32 台网关 |
| --- | --- | --- |
| 每间 4 张卡，全部由门锁确认 | 416 张，4.3 秒 | 1664 张，5.3 秒 |
| 所有门同时远程开门，95% / 全部完成 | 1.1 秒 / 1.1 秒 | 1.1 秒 / 1.2 秒 |
| 整栋紧急全开全部确认 | 1.2 秒 | 1.2 秒 |
| 网关断电后由备网关送达删除指令 | 约 67 秒 | 未测 |

这些数字来自模拟的蓝牙空口，不包含真实楼道的遮挡和干扰，不能当作现场指标。微信界面、手机蓝牙兼容性、真实网关并发和锁端掉电行为都要用实机验证。开发板适配中的动态组密钥存储还没有全部接通，所以整栋控制采用逐把下发，不依赖组播。
