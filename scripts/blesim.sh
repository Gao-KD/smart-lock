#!/usr/bin/env bash
# 纯蓝牙版一键模拟：虚拟门锁(blesim，跑真实门锁固件 + BLE 节点) + 每 20 间一台蓝牙网关 + 平台(内置 MQTT)。
#
#   scripts/blesim.sh                         # 默认 4 层 x 40 间 = 160 把锁，8 台网关
#   FLOORS=6 ROOMS=30 LOCKS_PER_GW=15 scripts/blesim.sh
#   GW_IMPL=c scripts/blesim.sh               # 网关换成 nRF52832 固件的 C 代码(主机版 gw_host)，
#                                             # 15 条连接 → 默认每台 10 间(+5 备用)
#
# 打开 http://localhost:8080 ；另开终端跑端到端场景：
#   (cd platform && go run ./cmd/bledemo all)
# 日志在 .blesim/logs/ 。Ctrl+C 停止全部进程。协议见 docs/ble/protocol.md。
set -euo pipefail
cd "$(dirname "$0")/.."

BUILDING=${BUILDING:-1}
FLOORS=${FLOORS:-4}
ROOMS=${ROOMS:-40}
GW_IMPL=${GW_IMPL:-go}
if [[ "$GW_IMPL" == c ]]; then LOCKS_PER_GW=${LOCKS_PER_GW:-10}; else LOCKS_PER_GW=${LOCKS_PER_GW:-20}; fi
HTTP_PORT=${HTTP_PORT:-8080}
MQTT_PORT=${MQTT_PORT:-1883}
BLE_PORT=${BLE_PORT:-9300}
CTRL_PORT=${CTRL_PORT:-9400}
HEARTBEAT_S=${HEARTBEAT_S:-1800}
GW_PER_FLOOR=$(( (ROOMS + LOCKS_PER_GW - 1) / LOCKS_PER_GW ))
GATEWAYS=$(( FLOORS * GW_PER_FLOOR ))

need() { command -v "$1" >/dev/null || { echo "缺少 $1，请先安装（见 README）"; exit 1; }; }
need cmake; need go; need cc

echo "==> 编译门锁固件(主机版)与 blesim"
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release >/dev/null
cmake --build build -j >/dev/null
echo "==> 编译蓝牙网关与平台"
mkdir -p .blesim/bin .blesim/logs .blesim/state
(cd gateway && go build -o ../.blesim/bin/blegw ./cmd/blegw)
(cd platform && go build -o ../.blesim/bin/platform ./cmd/platform)

pids=()
cleanup() {
  echo; echo "==> 停止模拟"
  for p in "${pids[@]}"; do kill "$p" 2>/dev/null || true; done
  wait 2>/dev/null || true
}
trap cleanup EXIT INT TERM

./build/firmware/blesim --building "$BUILDING" --floors "$FLOORS" --rooms "$ROOMS" \
  --locks-per-gw "$LOCKS_PER_GW" --port "$BLE_PORT" --ctrl "$CTRL_PORT" \
  --heartbeat-s "$HEARTBEAT_S" > .blesim/logs/blesim.log 2>&1 &
pids+=($!)

.blesim/bin/platform -embedded-broker ":$MQTT_PORT" -mqtt "tcp://127.0.0.1:$MQTT_PORT" \
  -http ":$HTTP_PORT" -locksim "" -building "$BUILDING" \
  -floors "$FLOORS" -rooms "$ROOMS" -locks-per-gw "$LOCKS_PER_GW" \
  -offline-after "$(( HEARTBEAT_S * 3 + 10 ))s" > .blesim/logs/platform.log 2>&1 &
pids+=($!)
sleep 1

for i in $(seq 1 "$GATEWAYS"); do
  if [[ "$GW_IMPL" == c ]]; then
    ./build/firmware/gateway/gw_host --building "$BUILDING" --index "$i" --mqtt "127.0.0.1:$MQTT_PORT" \
      --ble "127.0.0.1:$(( BLE_PORT + i - 1 ))" --config ".blesim/state/gw_host-$i.config.json" \
      > ".blesim/logs/gw_host-$i.log" 2>&1 &
    pids+=($!)
    continue
  fi
  .blesim/bin/blegw -building "$BUILDING" -index "$i" -floors "$FLOORS" -rooms "$ROOMS" \
    -locks-per-gw "$LOCKS_PER_GW" -mqtt "tcp://127.0.0.1:$MQTT_PORT" \
    -ble "127.0.0.1:$(( BLE_PORT + i - 1 ))" -outbox ".blesim/state/blegw-$i.outbox" -config ".blesim/state/blegw-$i.config.json" \
    > ".blesim/logs/blegw-$i.log" 2>&1 &
  pids+=($!)
done

echo
echo "纯蓝牙模拟已启动：$FLOORS 层 x $ROOMS 间 = $(( FLOORS * ROOMS )) 把锁，$GATEWAYS 台蓝牙网关（每台主管 $LOCKS_PER_GW 间，兼做邻段备用）"
echo "控制台 http://localhost:$HTTP_PORT ；端到端场景: (cd platform && go run ./cmd/bledemo -locks-per-gw $LOCKS_PER_GW all)"
wait
