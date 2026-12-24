# BLE edition lock on the nRF54L15 DK (PCA10156), nRF Connect SDK (Zephyr).
#
#   west build -b nrf54l15dk/nrf54l15/cpuapp firmware/lock/port/ncs
#   west flash
#
# The lock logic (firmware/lock, common/slp) is the same code as on the
# nRF52 DK prototype, the EFR32 board and the simulator; this directory is
# only the port: board pins (boards/*.overlay), hal.h (src/hal_ncs.c), the
# Zephyr Bluetooth peripheral (src/ble_periph.c), card reader and keypad
# (src/periph_ncs.c) and the console (src/main.c).
# Bench guide: docs/ble/nrf54l15-dk-lock-bench.md.
cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(smartlock_lock_ncs C)

set(ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../../../..)
set(LOCK ${ROOT}/firmware/lock)
set(SLP  ${ROOT}/common/slp)

target_sources(app PRIVATE
  src/main.c
  src/ble_periph.c
  src/hal_ncs.c
  src/console.c
  src/periph_ncs.c
  src/ota_ncs.c
  ${LOCK}/core/lock_core.c
  ${LOCK}/credential/credential.c
  ${LOCK}/credential/offline_pwd.c
  ${LOCK}/app/lock_app.c
  ${LOCK}/app/lock_ota.c
  ${LOCK}/app/lock_voice.c
  ${LOCK}/app/lock_main_ble.c
  ${LOCK}/mac/lock_mac.c
  ${LOCK}/ble/ble_link.c
  ${LOCK}/ble/ble_node.c
  ${LOCK}/drivers/keypad.c
  ${LOCK}/drivers/fm17550.c
  ${SLP}/src/app.c
  ${SLP}/src/ble.c
  ${SLP}/src/sha256.c
  ${SLP}/src/frame.c
  ${SLP}/src/secure.c
  ${SLP}/src/security.c
  ${SLP}/src/slot.c
  # DK prototype: keys in RAM, software AES, as on the nRF52 DK.
  # Production board: PSA Crypto with keys in the KMU (docs/ble/nrf54l15-lock.md).
  ${SLP}/port/host/crypto_host.c
)

target_include_directories(app PRIVATE
  src
  ${LOCK}/hal ${LOCK}/core ${LOCK}/credential ${LOCK}/app ${LOCK}/mac ${LOCK}/ble ${LOCK}/drivers
  ${SLP}/include
)

# Same key-table sizes as the nRF52 DK lock (Makefile there).
target_compile_definitions(app PRIVATE SLP_HOST_MAX_KEYS=12 SLP_HOST_SESSION_KEYS=4)
