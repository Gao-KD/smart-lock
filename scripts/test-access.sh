#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
cmake -S . -B build/access -DCMAKE_BUILD_TYPE=Debug
cmake --build build/access --target ble_tests -j4
ctest --test-dir build/access -R '^ble_tests$' --output-on-failure
node tools/miniprogram/ble-open/test/proto.test.js
node tools/miniprogram/ble-open/test/packet.test.js
node tools/miniprogram/ble-open/test/access-page.js
node tools/miniprogram/ble-open/test/staff.test.js
export SL_BLE_TEST="$PWD/build/access/firmware/ble_tests"
cd platform
go test -count=1 -run 'TestIoT|TestServiceReplacement' ./internal/console ./internal/fleet
