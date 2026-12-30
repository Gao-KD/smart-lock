#!/usr/bin/env bash
# 独立 IoT 平台（platform -iot）整套联调：虚拟门锁运行真实门锁固件，经蓝牙网关和 MQTT 接到平台，
# 测试程序只用对外接口操作。包括出厂导入、绑定、批量授权、同时远程开门、整栋控制、网关断电和平台强制重启，
# 以及向总后台（cmd/hq）上报状态。
#
#   scripts/iot-e2e.sh          # 4 层 x 26 间 = 104 把锁，8 台网关，跑完退出
#   STEPS=bulk scripts/iot-e2e.sh  # 中间只跑这一步
#   KEEP=1 scripts/iot-e2e.sh   # 跑完不退出，浏览器打开 http://localhost:8080 看运维网页
set -euo pipefail
cd "$(dirname "$0")/.."

FLOORS=${FLOORS:-4}
ROOMS=${ROOMS:-26}
LOCKS_PER_GW=${LOCKS_PER_GW:-13} # -iot 每台网关最多主管 13 把
HTTP_PORT=${HTTP_PORT:-8080}
MQTT_PORT=${MQTT_PORT:-1883}
BLE_PORT=${BLE_PORT:-9300}
CTRL_PORT=${CTRL_PORT:-9400}
HQ_PORT=${HQ_PORT:-8090}
GATEWAYS=$(( FLOORS * ((ROOMS + LOCKS_PER_GW - 1) / LOCKS_PER_GW) ))
export SL_IOT_TOKEN=${SL_IOT_TOKEN:-e2e-partner-token-0123456789abcdef}
export SL_OPS_TOKEN=${SL_OPS_TOKEN:-e2e-operator-token-0123456789abcde}
export SL_HQ_TOKEN=${SL_HQ_TOKEN:-e2e-head-office-token-0123456789ab}

W=$PWD/.iot-e2e
rm -rf "$W"
mkdir -p "$W/bin" "$W/logs" "$W/state"
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release > "$W/logs/build.log"
cmake --build build --target blesim -j4 >> "$W/logs/build.log"
(cd gateway && go build -o "$W/bin/blegw" ./cmd/blegw)
(cd platform && go build -o "$W/bin/" ./cmd/platform ./cmd/hq ./cmd/iotdemo)

pids=()
cleanup() {
  local code=$?
  for p in "${pids[@]}"; do kill "$p" 2>/dev/null || true; done
  wait 2>/dev/null || true
  if (( code )); then tail -n 30 "$W"/logs/platform.log "$W"/logs/blesim.log "$W"/logs/blegw-1.log; fi
}
trap cleanup EXIT

./build/firmware/blesim --building 1 --floors "$FLOORS" --rooms "$ROOMS" --locks-per-gw "$LOCKS_PER_GW" \
  --port "$BLE_PORT" --ctrl "$CTRL_PORT" --heartbeat-s 1800 > "$W/logs/blesim.log" 2>&1 &
pids+=($!)
# 只借用它内置的 MQTT，正式环境用 Mosquitto 等独立服务并开启认证。
"$W/bin/platform" -embedded-broker "127.0.0.1:$MQTT_PORT" -mqtt "tcp://127.0.0.1:$MQTT_PORT" -http 127.0.0.1:0 \
  -locksim "" -tenant broker-only -floors 0 -rooms 0 > "$W/logs/broker.log" 2>&1 &
pids+=($!)

"$W/bin/platform" importkey -out "$W/state" > /dev/null
demo() {
  "$W/bin/iotdemo" -url "http://127.0.0.1:$HTTP_PORT" -ctrl "127.0.0.1:$CTRL_PORT" -import-key "$W/state/import.key" \
    -hq "http://127.0.0.1:$HQ_PORT" -floors "$FLOORS" -rooms "$ROOMS" -locks-per-gw "$LOCKS_PER_GW" "$@"
}
"$W/bin/hq" -data "$W/state/hq" -http "127.0.0.1:$HQ_PORT" > "$W/logs/hq.log" 2>&1 &
pids+=($!)
for _ in $(seq 1 50); do curl -sf "http://127.0.0.1:$HQ_PORT/" > /dev/null && break; sleep 0.2; done
SL_HQ_CODE=$(demo hq-add)
export SL_HQ_CODE

start_platform() {
  "$W/bin/platform" -iot -fleet "$W/state/fleet" -import-key "$W/state/import.key" -tenant school-e2e -hq "http://127.0.0.1:$HQ_PORT" \
    -mqtt "tcp://127.0.0.1:$MQTT_PORT" -http "127.0.0.1:$HTTP_PORT" >> "$W/logs/platform.log" 2>&1 &
  platform=$!
  pids+=("$platform")
  for _ in $(seq 1 50); do
    curl -sf "http://127.0.0.1:$HTTP_PORT/" > /dev/null && return
    sleep 0.2
  done
  echo "平台没有启动"; return 1
}
start_platform
for i in $(seq 1 "$GATEWAYS"); do
  "$W/bin/blegw" -tenant school-e2e -building 1 -index "$i" -mqtt "tcp://127.0.0.1:$MQTT_PORT" -max-conns 20 \
    -ble "127.0.0.1:$(( BLE_PORT + i - 1 ))" -outbox "$W/state/blegw-$i.outbox" -config "$W/state/blegw-$i.json" \
    > "$W/logs/blegw-$i.log" 2>&1 &
  pids+=($!)
done

# shellcheck disable=SC2086
demo setup ${STEPS-bulk remote offline} queue
kill -9 "$platform"
wait "$platform" 2>/dev/null || true
start_platform
demo queue-done hq-check hq-access

if [[ -n "${KEEP:-}" ]]; then
  echo "运维网页 http://localhost:$HTTP_PORT ，密钥 $SL_OPS_TOKEN
总后台 http://localhost:$HQ_PORT ，密钥 $SL_HQ_TOKEN
Ctrl+C 停止"
  wait
fi
