#!/usr/bin/env bash
# Compile check of the nRF52 ports: the gateway (firmware/gateway/port/nrf52)
# and the DK lock prototype (firmware/lock/port/nrf52), for both DKs
# (PCA10056 = nRF52840, PCA10040 = nRF52832).
# With the real SDKs:   SDK=/path/nRF5_SDK_17.1.1_8173c8a IOLIB=/path/ioLibrary_Driver firmware/tools/nrf52_check.sh
#   -> runs the ports' Makefiles (full build, .hex) for both boards.
# Without them: compiles the ports and the portable code for Cortex-M4 with
#   arm-none-eabi-gcc against tools/nrf52_stubs (declarations only), which
#   catches type errors and warnings but not SDK version mismatches.
set -euo pipefail
cd "$(dirname "$0")/.."
GW=gateway/port/nrf52
LK=lock/port/nrf52
if [[ -n "${SDK:-}" && -n "${IOLIB:-}" ]]; then
  for b in pca10056 pca10040; do
    make -C "$GW" BOARD=$b SDK="$SDK" IOLIB="$IOLIB"
    make -C "$LK" BOARD=$b SDK="$SDK"
  done
  exit
fi
CC=${CC:-arm-none-eabi-gcc}
BASE=(-mcpu=cortex-m4 -mthumb -mfloat-abi=hard -mfpu=fpv4-sp-d16 -std=gnu99 -Os -Wall -Wextra -Werror
  -Wno-unused-parameter -fshort-enums -I tools/nrf52_stubs -I ../common/slp/include)
for b in "PCA10056 -DNRF52840_XXAA -DGW_MAX_CONNS=20 -DGW_MAX_LOCKS=30u -DSLP_HOST_MAX_KEYS=34 -DGW_OUTBOX_BYTES=16384" \
         "PCA10040 -DNRF52832_XXAA -DGW_MAX_CONNS=15 -DGW_MAX_LOCKS=24u -DSLP_HOST_MAX_KEYS=28 -DGW_OUTBOX_BYTES=4096"; do
  read -r name defs <<<"$b"
  # shellcheck disable=SC2206
  D=(-DBOARD_$name $defs -DSLP_HOST_SESSION_KEYS=2)
  for f in "$GW"/*.c gateway/core/*.c ../common/slp/src/*.c ../common/slp/port/host/crypto_host.c; do
    "$CC" "${BASE[@]}" "${D[@]}" -I "$GW" -I "$GW/config" -I gateway/core -c "$f" -o /dev/null
  done
  if [[ -d "$LK" ]]; then
    LI=(-I "$LK" -I "$LK/config" -I "$GW" -I lock/hal -I lock/core -I lock/credential -I lock/app -I lock/mac -I lock/ble -I lock/drivers)
    for f in "$LK"/*.c lock/core/*.c lock/credential/*.c lock/app/lock_app.c lock/app/lock_ota.c lock/app/lock_voice.c lock/app/lock_main_ble.c lock/mac/*.c \
             lock/ble/*.c lock/drivers/keypad.c; do
      cm=""; [[ $name == PCA10040 ]] && cm=-DCRED_MAX=200
      "$CC" "${BASE[@]}" -DBOARD_$name $cm -DSLP_HOST_MAX_KEYS=12 -DSLP_HOST_SESSION_KEYS=4 "${LI[@]}" -c "$f" -o /dev/null
    done
  fi
  echo "nrf52 ports ($name): compile check ok (stub SDK headers)"
done
