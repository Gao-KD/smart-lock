#!/usr/bin/env bash
# Build check of the nRF54L15 DK lock (firmware/lock/port/ncs) with the
# nRF Connect SDK. Run it inside an NCS environment (west and the Zephyr
# toolchain on PATH, ZEPHYR_BASE set), e.g. the nRF Connect for VS Code
# terminal or `nrfutil sdk-manager toolchain launch --shell`.
#   firmware/tools/ncs_check.sh            -> build/ncs_check/
set -euo pipefail
cd "$(dirname "$0")/../.."
: "${ZEPHYR_BASE:?run inside an nRF Connect SDK environment (ZEPHYR_BASE not set)}"
west build -p always -b nrf54l15dk/nrf54l15/cpuapp -d build/ncs_check firmware/lock/port/ncs
echo "nrf54l15 lock: build ok (MCUboot + app: build/ncs_check; update image: build/ncs_check/ncs/zephyr/zephyr.signed.bin)"
