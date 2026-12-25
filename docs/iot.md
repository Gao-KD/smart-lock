# 学校内网 IoT 试点与宿管对接

当前交付面向单校、单实例的联调。每所学校单独部署，沿用现有 BLE 主备网关和锁端 C 协议。公租房、酒店或公寓可以把学号、宿舍、退宿时间替换为本地的租客标识、房间和入住期限。平台只接收校内数字用户编号、设备号、授权范围与期限。

## 边界与模式

```text
第三方宿管 / 自研宿管 ── 服务端令牌 ── /iot/v1/locks/* ┐
校内运维系统 ── 运维令牌 ── /api/fleet + work-orders ─┼─ 单校 IoT 平台 ── 内网 MQTT ── Nordic 网关 ── BLE ── 锁
学生或维修员的小程序 ── 一次性码 ── /mobile/v1/* ───┘
                  └─────────────────── 手机 BLE 直连 ──────────────────────────────── 锁
```

| 决策 | 宿管系统 | IoT 平台 |
| --- | --- | --- |
| 分房、入住、换宿、退宿 | 校验身份和床位，保存住户授权清单，决定有效期 | 管理锁与房间、网关的绑定，按请求签发短时钥匙或下发凭证 |
| 挂失与换锁 | 停止旧授权，记录工单和新设备号，按有效入住清单重发 | 校验设备回执，转移房间关系，使用新锁独立密钥 |
| 门锁状态 | 根据业务展示进度和异常 | 按校内台账校验网关路由，跟踪下发至门锁执行结果 |

- **仅手机**。安装时指定 `phone_only:true`，维修员到场扫码激活。未激活的锁仍是出厂体验状态，不能交付住户。激活后不分配网关，不接受任意卡和体验密码。手机联网领钥匙，近场 BLE 开门。没有实时远程控制、在线告警、批量写卡或实时日志回传。换电后如果时间未知，住户钥匙暂停使用，由维修员巡检校时。
- **网关联机**。主备网关下发校园卡、指纹或人脸的凭证引用。门锁在本地判断，手机仍直连锁。现有卡逻辑只比较 UID。指纹、人脸仅定义模块内模板的索引，尚无采集、模板分发、活体检测和硬件比对。不要将原始生物数据放入这些接口。现场卡介质和认证方式需与学校一卡通另行联调。
- 两种模式可同楼混用。锁号使用平台返回的 16 位小写十六进制 EUI，用户号为 1 至 4294967295。一个楼栋内房间号唯一，同房多人用不同用户号。模式切换须先停用、受控解绑，再重新安装。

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

以上命令启动无网关服务。联机或混合楼栋给进程设置 `SL_MQTT_USER`、`SL_MQTT_PASSWORD`，把末尾替换为 `-mqtt tcp://127.0.0.1:1883`，指向同机受管 Broker。网关填入该 Broker 的校内地址。网关身份与平台的租户、设备 ID、写号文件必须一致。实际部署给每台网关分配单独的 MQTT 凭据和主题权限，只允许发布自己的 `sl/v1/school-a/{gateway}/up/#` 和订阅自己的 `down/#`。设备侧现有 TCP 传输仍需隔离，校内交换机使用受控 VLAN。平台需要独立的内网时间源。

`-iot` 默认只监听回环，要求两种服务端令牌不同且各至少 32 字符。未启用旧控制台、匿名钥匙接口、模拟身份和内置匿名 Broker。校园 HTTPS 反向代理只向手机开放 `/mobile/v1/`，宿管及运维接口分别限制在授权后端网络。配置受信任证书、校园 DNS、微信业务域名、访问速率与日志脱敏。学生在校园网外如果没有受控接入路径，无法新领钥匙。不要直接暴露旧演示端口。

## 从写号到入住

下面示例假定设备已按[出厂流程](manufacturing.md)写号，示例 EUI 和时间须替换为实际值。运维后端和宿管后端分别设置各自令牌，不能放进小程序或前端页面。

```sh
LOCK=5a00000000010101
OPS="Authorization: Bearer $SL_OPS_TOKEN"
PARTNER="Authorization: Bearer $SL_IOT_TOKEN"
JSON="Content-Type: application/json"

# 导入产线加密 CSV，逐行检查 errors
curl -fsS -H "$OPS" --data-binary @devices.csv "$SL_URL/api/fleet/import"
curl -fsS -H "$OPS" "$SL_URL/api/fleet"

# 无网关房间
curl -fsS -H "$OPS" -H "$JSON" "$SL_URL/api/fleet/install" \
  -d '{"code":"5a00000000010101","building":"A","floor":2,"room":"201","phone_only":true}'

# 另一个联机房间，先登记网关再登记锁
curl -fsS -H "$OPS" -H "$JSON" "$SL_URL/api/fleet/install" \
  -d '{"code":"6a00000000000101","building":"A","floor":2,"position":1}'
curl -fsS -H "$OPS" -H "$JSON" "$SL_URL/api/fleet/install" \
  -d '{"code":"5a00000000010102","building":"A","floor":2,"room":"202"}'
```

有网关时台账按楼栋、信号和负载分配。联机锁进入 `assigned` 后可由网关连接并下发 CONFIG，或未连接时在现场手机激活。网关未到位时先保持 `installed`。仅手机锁在 `installed` 时发激活工单。等待 `bound` 后才能发住户票据。激活时先校时，随后检查锁端回执，厂测旧固件必须先适配 [PHONE_ONLY](ble/lock-protocol.md#136-仅手机激活-phone_only-0x33)。模式和房间信息在台账中持久化。

```sh
curl -fsS -H "$OPS" -H "$JSON" "$SL_URL/iot/v1/locks/$LOCK/work-orders" \
  -d '{"user_id":9001,"action":"activate"}'
# 运维系统仅把返回的 ticket 字符串编码成二维码，微信小程序扫码、核对锁身并执行
curl -fsS -H "$PARTNER" "$SL_URL/iot/v1/locks/$LOCK"
# 入住系统在登录且校验本人床位后调用
curl -fsS -H "$PARTNER" -H "$JSON" "$SL_URL/iot/v1/locks/$LOCK/tickets" \
  -d '{"user_id":45,"valid_to":"2035-07-01T12:00:00+08:00"}'
```

响应中 `ticket` 为一次性随机码，`redeem_by` 最迟 2 分钟，`valid_to` 为会话结束时间。不要编码服务端令牌、手机号、开门密钥或可更改的角色和服务器地址。扫码相当于领取授权，须由可信后台向本人显示。当前没有微信身份与学校统一身份的绑定，二维码被代扫会转移授权。

## 发卡、模板引用和退宿

```sh
NETLOCK=5a00000000010102
curl -fsS -H "$PARTNER" -H "$JSON" -H 'Idempotency-Key: term-01-202-45-card-v1' \
  "$SL_URL/iot/v1/locks/$NETLOCK/credentials" \
  -d '{"action":"grant","user_id":45,"kind":"card","uid":"aabbccdd","valid_to":"2035-07-01T12:00:00+08:00"}'
# 将返回的 msg_id 填入下式
curl -fsS -H "$PARTNER" "$SL_URL/iot/v1/commands/$MSG_ID"

# 仅撤销手机领取资格与现有会话，适用于两种模式
curl -fsS -X DELETE -H "$PARTNER" "$SL_URL/iot/v1/locks/$LOCK/users/45/phone"
# 联机退宿，同时清理手机会话并下发按用户删除凭证
curl -fsS -H "$PARTNER" -H "$JSON" -H 'Idempotency-Key: term-01-202-45-out' \
  "$SL_URL/iot/v1/locks/$NETLOCK/credentials" -d '{"action":"revoke_user","user_id":45}'
```

- 发卡 UID 为 4、7 或 10 字节十六进制。指纹、人脸改为 `"kind":"fingerprint","index":13` 或 `"kind":"face","index":5` 并去掉 uid。索引为 uint16，小端编码。期限用带时区的 RFC3339，最晚为 Unix 秒 0xffffffff。
- 每笔凭证变更指定独立的 `Idempotency-Key`，最多 96 字符。同一安装实例和相同内容在进程内 24 小时返回原指令号，不同内容返回 409。HTTP 202 代表受理。按 `queued → accepted → delivered → executed` 查询，只有 `executed` 且 `result=OK` 才确认生效。失败、超时、重复或 503 均需核对。不得把已投递当成已删除。撤销或重新授权后，平台不再补发同一用户或同一凭证的旧授权；旧授权若仍从断网的网关晚到，平台会自动再删一次该凭证。平台重启会丢失这份对应关系，重启前后的撤销仍要对账。
- 退宿时宿管先停发票据，再做撤销。已领到的离线钥匙可在剩余有效期内使用，正常校时下最长约 15 分钟。住户会话最长 7 天且不超过入住期限。手机进程退出后需重新扫码。手机离线、锁离线和校园网不可达是三种不同故障，须分别验收。

### 无需先开发宿管前端的联调工具

[命令行工具](../tools/iot/iotctl.py) 使用同样的 SL_URL 和令牌。二维码依赖 `qrcode>=7.4`，已列入 [写号工具依赖](../tools/provision/requirements.txt)。仅在有人看管的私有终端显示，注意清除终端回滚记录。以下命令演示不同工单，按需选用。

```sh
python3 tools/iot/iotctl.py ticket activate "$LOCK" 9001
python3 tools/iot/iotctl.py ticket open "$LOCK" 45 --until 2035-07-01T12:00:00+08:00
python3 tools/iot/iotctl.py ticket inspect "$LOCK" 9001
python3 tools/iot/iotctl.py ticket replace "$LOCK" 9001 --spare 5a00000000010105
python3 tools/iot/iotctl.py ticket sync "$NETLOCK" 9001 --grants room-202.csv

python3 tools/iot/iotctl.py batch tools/iot/example.csv
python3 tools/iot/iotctl.py batch campus.csv --apply --wait 15
```

[示例名单](../tools/iot/example.csv) 含发卡、模板索引、联机退宿和仅撤销手机四类操作。默认为全表格式校验，不联系服务器。使用 `--apply` 后串行发送并按行输出请求号、指令号和状态。结果不明确时跳过这把锁的后续行，继续其他锁，返回非零退出码。不要自动重发整批。规模化对接应由宿管保存业务流水、按锁排序并跨网关限流。

## 手机和维修协议

[同一微信小程序](../tools/miniprogram/ble-open/README.md) 按服务器返回的操作显示界面。统一使用 JSON POST。

| 路径 | 入参 | 返回与约束 |
| --- | --- | --- |
| `/mobile/v1/exchange` | `{"ticket":"..."}` | 一次性换取 session、lock、room、action、phone_only 和 valid_to |
| `/mobile/v1/key` | `{"lock":"16位EUI"}` | 住户令牌换取 token_pub 和 phone_key，锁端挑战应答，手机校验开门结果 |
| `/mobile/v1/package` | 同上 | 维修会话最长 10 分钟，工单包最长 2 分钟，包含校时和指定操作的密文 |
| `/mobile/v1/receipts` | `{"lock":"16位EUI","relay_up":["十六进制回执", "..."]}` | 验证每步的设备、鉴别码、序号顺序、指令号、结果和期限。仅手机激活还要求状态 2 |

后三项使用 `Authorization: Bearer <session>`。小程序持有短期派生密钥，不能获取设备 K_app。维修端须扫描锁身 `SL1:L:<EUI>`，执行清除前还要二次确认。完整上传后如果 HTTP 返回丢失，会话期限内重复提交相同回执可取回结果。未确认时保留页面并重传，切勿根据手机写入成功直接更新房间。

| 工单 action | 使用条件和结果 |
| --- | --- |
| inspect | 校时和查询状态，检查电池和凭证数量 |
| sync | 已绑定网关的锁，运维后端提供 grants 数组，内容为 1 至 8 条经宿管核准的 grant 录入请求。小程序仅显示条数，验过现场巡检回执后平台经网关发送，查询进度复用同一份回执，全部确认才显示成功 |
| activate | 仅手机启用 PHONE_ONLY，联机采用主备 CONFIG |
| unbind | 仅限已停用且有人看管的旧锁，执行全部清除，释放房间，旧锁退回 registered |
| replace | 额外传 `"replacement":"新锁EUI"`，要求已登记空闲备件。先验旧锁清除指令回执，再转移房间、模式与网关。手机按返回提示扫码激活新锁。联机备件激活后才加入网关名单 |

补发名单与批量 CSV 表头相同，仅填同一把锁的 grant。宿管应使用新的授权快照，撤销成员时同时作废尚未执行且含该成员的补发工单。已进入网关队列的操作必须另行对账。查询补发进度时 `sync=pending` 表示等待锁端确认，`ok` 为全部成功，`uncertain` 需人工核对。每次新签发的工单彼此独立。

**清除会删除凭证和日志，旧锁回到出厂体验模式，任意卡和体验密码可能开门。** 先导出需要保留的记录，拆下或隔离旧锁。回执表示设备接受清除任务，仍须复位后核查。中断换锁时查台账，若新锁处于待激活状态就重新签发 activate 工单。已损坏且无法回执的锁不自动跳过核验，需另建资产报废审批。新锁激活后由宿管按当前住户名单重新下发，生物模块按实际情况重新录入。旧锁密钥和旧手机会话不会迁移。

## 试点关卡

1. 运行 `scripts/test-access.sh`，用实际 Go 签发、JS 蓝牙客户端和 C 锁协议测试激活、开门、巡检和解绑，模拟微信传输。主机楼栋测试另用 `GW_IMPL=c LOCKS_PER_GW=10 scripts/blesim.sh`，另开终端执行 `(cd platform && go run ./cmd/bledemo -locks-per-gw 10 all)`。该楼栋仿真使用模拟平台，不能替代真实 Broker 与设备联调。
2. 先用一间空房分别测试仅手机和联网。核对错误锁号、越权、重复领码、退宿、换电、断网、异步回执重传、旧锁退出、新锁重新发卡和主备接管。用实际 iOS 和 Android 微信确认随机数、扫码、MTU、订阅顺序。逐项记录锁实物状态。
3. 扩展到一层楼前核对 [网关容量及样板](../hardware/gateway/README.md)。仅手机模式重点验证时钟保持、校时恢复和开门记录容量。联机模式测试交换机断电和同一批指令重连补发。主备自动分配仍需人工核对故障负载，不能以设备名单长度推算并发能力。
4. 全校投用前补齐持久业务队列、回执与工单审计、设备状态对账、多用户权限和统一身份、密钥托管和轮换、设备侧传输保护、签名升级与灾备恢复。当前台账、密钥封装和下行序号预留写入本地文件，**票据、会话、幂等记录、指令队列和回执缓存仅在进程内**。重启后须重新授权并核对未完成操作。单套数据目录只运行一个进程。当前实现不包含完整宿管前端、学校 SSO 和已发布的微信应用。

## 本次验证覆盖范围

| 项目 | 结果与范围 |
| --- | --- |
| 嘉立创工程 | 已导出双层板、原理图、BOM、坐标和 Gerber，PCB DRC 无违规。排针料号警告仍待选料复核 |
| 编译 | 网关 SL-GW-A 和 PCA10056、门锁协议参考端 PCA10056 已交叉编译。其余 NCS 和 EFR32 端口的 GATT 兼容改动未在对应 SDK 上编译 |
| 协议与平台 | 主机 CTest 10 项、3 个 Go 模块的 go vet 和竞态检测、JS 协议测试、Python 工具 4 项通过 |
| 手机 | 仅手机和有网关两种模式均以 Go HTTP 处理器、实际 JS 蓝牙客户端和 C 协议节点联调。微信 API 和 GATT 传输用模拟实现。现场补发验证至 MQTT 发布对象和模拟加密回执 |
| 楼栋 | 独立模拟平台、16 个 C 网关进程、160 把 C 模拟锁通过连接、批量发卡、高峰、断电接管、遮挡补传和手机凭证六个场景。一次断电测试中首把锁约 66 秒切换，实际楼栋结果待测 |

现有开发板适配中的动态组密钥存储回调尚未全部接通，暂按逐锁单播验收，不能由 CONFIG 成功推断整楼组播可用。通信恢复、未知时钟下的维护校时与过期策略、掉电后状态保持和清除完成仍须在实机验证。本次未修改门锁 PCB，未做国产芯片选型和新硬件移植。
