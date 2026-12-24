#!/bin/sh
# Compile-checks the EFR32 lock board code (EFR32FG28) with arm-none-eabi-gcc against the Silicon Labs Simplicity SDK
# headers, without Simplicity Studio. Catches wrong API names, argument
# types, struct fields and register names; it does not link (that needs the
# generated project: autogen/, config/ and the stack libraries).
#
#   SDK=/path/to/simplicity_sdk firmware/tools/efr32_check.sh
#
# A sparse clone of github.com/SiliconLabs/simplicity_sdk is enough, see
# firmware/lock/port/efr32/README.md.
set -eu
: "${SDK:?set SDK to a simplicity_sdk checkout}"
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
STUBS=$ROOT/firmware/tools/efr32_stubs
CC=${CC:-arm-none-eabi-gcc}

common="-std=c99 -fsyntax-only -Wall -Wextra -Werror -Wno-unused-parameter -mcpu=cortex-m33 -mthumb -mfpu=fpv5-sp-d16 -mfloat-abi=hard
  -I$STUBS -I$SDK/platform/CMSIS/Core/Include -I$SDK/platform/common/inc -I$SDK/platform/emlib/inc
  -I$SDK/platform/service/sleeptimer/inc -I$SDK/platform/service/udelay/inc -I$SDK/platform/emdrv/gpiointerrupt/inc
  -I$SDK/platform/emdrv/nvm3/inc -I$SDK/platform/emdrv/common/inc -I$SDK/protocol/bluetooth/inc
  -I$SDK/util/third_party/mbedtls/include -I$SDK/platform/security/sl_component/sl_mbedtls_support/inc
  -I$SDK/platform/security/sl_component/sl_mbedtls_support/config -I$SDK/platform/security/sl_component/sl_psa_driver/inc
  -I$SDK/platform/security/sl_component/se_manager/inc
  -I$SDK/protocol/bluetooth/config -I$SDK/platform/service/sleeptimer/config
  -I$ROOT/common/slp/include"

check() { # device-define dir files...
  dev=$1; shift; inc=$1; shift
  for f in "$@"; do
    echo "  $f"
    # shellcheck disable=SC2086
    $CC $common -D"$dev" -I"$SDK/platform/Device/SiliconLabs/$inc/Include" $EXTRA "$f"
  done
}

echo "lock mainboard (EFR32FG28B322F1024IM68)"
EXTRA="-I$ROOT/firmware/lock/port/efr32 -I$ROOT/firmware/lock/hal -I$ROOT/firmware/lock/ble -I$ROOT/firmware/lock/app
  -I$ROOT/firmware/lock/core -I$ROOT/firmware/lock/credential -I$ROOT/firmware/lock/mac -I$ROOT/firmware/lock/drivers"
check EFR32FG28B322F1024IM68 EFR32FG28 "$ROOT"/firmware/lock/port/efr32/*.c
echo "  + portable lock logic and protocol library, built for Cortex-M33"
check EFR32FG28B322F1024IM68 EFR32FG28 "$ROOT"/common/slp/src/*.c "$ROOT"/firmware/lock/core/*.c \
  "$ROOT"/firmware/lock/credential/*.c "$ROOT"/firmware/lock/app/lock_app.c "$ROOT"/firmware/lock/app/lock_ota.c "$ROOT"/firmware/lock/app/lock_voice.c "$ROOT"/firmware/lock/app/lock_main_ble.c \
  "$ROOT"/firmware/lock/mac/*.c "$ROOT"/firmware/lock/ble/*.c "$ROOT"/firmware/lock/drivers/*.c

echo "ok"
