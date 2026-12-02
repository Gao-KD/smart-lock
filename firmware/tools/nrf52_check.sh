#!/usr/bin/env bash
# Compile check of the nRF52832 gateway port (firmware/gateway/port/nrf52).
# With the real SDKs:   SDK=/path/nRF5_SDK_17.1.0 IOLIB=/path/ioLibrary_Driver firmware/tools/nrf52_check.sh
#   -> runs the port's Makefile (full build, .hex).
# Without them: compiles the port and the portable core for Cortex-M4 with
#   arm-none-eabi-gcc against tools/nrf52_stubs (declarations only), which
#   catches type errors and warnings but not SDK version mismatches.
set -euo pipefail
cd "$(dirname "$0")/.."
P=gateway/port/nrf52
if [[ -n "${SDK:-}" && -n "${IOLIB:-}" ]]; then
  make -C "$P" SDK="$SDK" IOLIB="$IOLIB"
  exit
fi
CC=${CC:-arm-none-eabi-gcc}
FLAGS=(-mcpu=cortex-m4 -mthumb -mfloat-abi=hard -mfpu=fpv4-sp-d16 -std=gnu99 -Os -Wall -Wextra -Werror
  -Wno-unused-parameter -fshort-enums -DSLP_HOST_MAX_KEYS=28 -DSLP_HOST_SESSION_KEYS=2 -DGW_OUTBOX_BYTES=4096
  -I tools/nrf52_stubs -I "$P" -I gateway/core -I ../common/slp/include)
for f in "$P"/*.c gateway/core/*.c ../common/slp/src/*.c ../common/slp/port/host/crypto_host.c; do
  "$CC" "${FLAGS[@]}" -c "$f" -o /dev/null
done
echo "nrf52 port: compile check ok (stub SDK headers)"
