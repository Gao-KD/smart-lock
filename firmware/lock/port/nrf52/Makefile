# BLE lock prototype on a Nordic DK, arm-none-eabi-gcc.
#
#   BOARD=pca10056  nRF52840 DK, S140 v7.2.0 (default)
#   BOARD=pca10040  nRF52 DK (nRF52832), S132 v7.2.0
#
#   make SDK=$HOME/nRF5_SDK_17.1.1_8173c8a
#   make flash_softdevice        # once per board
#   make flash                   # the lock
#   make erase                   # everything, including the identity
#   (nrfutil_flash / nrfutil_flash_softdevice / nrfutil_erase: same with nrfutil)
#
# docs/ble/dk-lock-prototype.md has the full steps.

BOARD  ?= pca10056
# nRF5 SDK 17.1.x (17.1.0 or 17.1.1: same SoftDevices, same examples). Default:
# the first ~/nRF5_SDK_17.1.* found. A path given as SDK=~/... reaches make
# with the ~ unexpanded under zsh, so ~ is expanded here.
SDK    ?= $(firstword $(wildcard $(HOME)/nRF5_SDK_17.1.*) $(HOME)/nRF5_SDK_17.1.1_8173c8a)
override SDK := $(patsubst ~/%,$(HOME)/%,$(patsubst ~,$(HOME),$(SDK)))
CROSS  ?= arm-none-eabi-
ROOT   := ../../../..
LOCK   := $(ROOT)/firmware/lock
GWPORT := $(ROOT)/firmware/gateway/port/nrf52

ifeq ($(BOARD),pca10056)
SD        := s140
SD_HEX    := s140_nrf52_7.2.0_softdevice.hex
CHIP_DEFS := -DNRF52840_XXAA -DBOARD_PCA10056 -DS140
STARTUP   := gcc_startup_nrf52840.S
SYSTEM    := system_nrf52840.c
else ifeq ($(BOARD),pca10040)
SD        := s132
SD_HEX    := s132_nrf52_7.2.0_softdevice.hex
# 64 KB RAM: 200 credentials instead of 1000 (~9 KB instead of ~44 KB)
CHIP_DEFS := -DNRF52 -DNRF52832_XXAA -DNRF52_PAN_74 -DBOARD_PCA10040 -DS132 -DCRED_MAX=200
STARTUP   := gcc_startup_nrf52.S
SYSTEM    := system_nrf52.c
else
$(error BOARD must be pca10056 (nRF52840 DK) or pca10040 (nRF52 DK))
endif
LDSCRIPT := lock_$(BOARD).ld

OUT    := build/$(BOARD)
TARGET := $(OUT)/smartlock_lock_$(BOARD)

SOFTDEVICE_HEX := $(SDK)/components/softdevice/$(SD)/hex/$(SD_HEX)
SDK_CONFIG_SRC := $(SDK)/examples/ble_peripheral/ble_app_uart/$(BOARD)/$(SD)/config/sdk_config.h
SDK_CONFIG     := config/$(BOARD)/sdk_config.h

APP_SRC := \
  main.c ble_periph.c hal_nrf52.c \
  $(GWPORT)/console.c \
  $(GWPORT)/syscalls.c \
  $(GWPORT)/sdh_poll.c \
  $(LOCK)/core/lock_core.c \
  $(LOCK)/credential/credential.c \
  $(LOCK)/credential/offline_pwd.c \
  $(LOCK)/app/lock_app.c \
  $(LOCK)/app/lock_ota.c \
  $(LOCK)/app/lock_voice.c \
  $(LOCK)/app/lock_main_ble.c \
  $(LOCK)/mac/lock_mac.c \
  $(LOCK)/ble/ble_link.c \
  $(LOCK)/ble/ble_node.c \
  $(LOCK)/drivers/keypad.c \
  $(ROOT)/common/slp/src/app.c \
  $(ROOT)/common/slp/src/ble.c \
  $(ROOT)/common/slp/src/sha256.c \
  $(ROOT)/common/slp/src/frame.c \
  $(ROOT)/common/slp/src/secure.c \
  $(ROOT)/common/slp/src/security.c \
  $(ROOT)/common/slp/src/slot.c \
  $(ROOT)/common/slp/port/host/crypto_host.c

SDK_SRC := \
  $(SDK)/modules/nrfx/mdk/$(STARTUP) \
  $(SDK)/modules/nrfx/mdk/$(SYSTEM) \
  $(SDK)/components/libraries/util/app_error.c \
  $(SDK)/components/libraries/util/app_error_handler_gcc.c \
  $(SDK)/components/libraries/util/app_error_weak.c \
  $(SDK)/components/libraries/util/app_util_platform.c \
  $(SDK)/components/libraries/util/nrf_assert.c \
  $(SDK)/components/libraries/atomic/nrf_atomic.c \
  $(SDK)/components/libraries/atomic_fifo/nrf_atfifo.c \
  $(SDK)/components/libraries/crc16/crc16.c \
  $(SDK)/components/libraries/fds/fds.c \
  $(SDK)/components/libraries/fstorage/nrf_fstorage.c \
  $(SDK)/components/libraries/fstorage/nrf_fstorage_sd.c \
  $(SDK)/components/libraries/fifo/app_fifo.c \
  $(SDK)/components/libraries/uart/app_uart_fifo.c \
  $(SDK)/components/libraries/experimental_section_vars/nrf_section_iter.c \
  $(SDK)/components/libraries/strerror/nrf_strerror.c \
  $(SDK)/components/softdevice/common/nrf_sdh.c \
  $(SDK)/components/softdevice/common/nrf_sdh_ble.c \
  $(SDK)/components/softdevice/common/nrf_sdh_soc.c \
  $(SDK)/integration/nrfx/legacy/nrf_drv_uart.c \
  $(SDK)/modules/nrfx/drivers/src/nrfx_uart.c \
  $(SDK)/modules/nrfx/drivers/src/nrfx_uarte.c \
  $(SDK)/modules/nrfx/drivers/src/prs/nrfx_prs.c \
  $(SDK)/modules/nrfx/soc/nrfx_atomic.c

INC := \
  . config/$(BOARD) config $(GWPORT) \
  $(LOCK)/hal $(LOCK)/core $(LOCK)/credential $(LOCK)/app $(LOCK)/mac $(LOCK)/ble $(LOCK)/drivers \
  $(ROOT)/common/slp/include \
  $(SDK)/components/softdevice/$(SD)/headers \
  $(SDK)/components/softdevice/$(SD)/headers/nrf52 \
  $(SDK)/components/softdevice/common \
  $(SDK)/components/libraries/util \
  $(SDK)/components/libraries/atomic \
  $(SDK)/components/libraries/atomic_fifo \
  $(SDK)/components/libraries/atomic_flags \
  $(SDK)/components/libraries/balloc \
  $(SDK)/components/libraries/memobj \
  $(SDK)/components/libraries/ringbuf \
  $(SDK)/components/libraries/mutex \
  $(SDK)/components/libraries/sortlist \
  $(SDK)/components/libraries/crc16 \
  $(SDK)/components/libraries/fds \
  $(SDK)/components/libraries/fstorage \
  $(SDK)/components/libraries/fifo \
  $(SDK)/components/libraries/uart \
  $(SDK)/components/libraries/delay \
  $(SDK)/components/libraries/experimental_section_vars \
  $(SDK)/components/libraries/strerror \
  $(SDK)/components/libraries/log \
  $(SDK)/components/libraries/log/src \
  $(SDK)/external/fprintf \
  $(SDK)/components/toolchain/cmsis/include \
  $(SDK)/components/boards \
  $(SDK)/integration/nrfx \
  $(SDK)/integration/nrfx/legacy \
  $(SDK)/modules/nrfx \
  $(SDK)/modules/nrfx/hal \
  $(SDK)/modules/nrfx/mdk \
  $(SDK)/modules/nrfx/drivers/include \
  $(SDK)/modules/nrfx/drivers/src/prs \
  $(SDK)/modules/nrfx/soc

DEFS := $(CHIP_DEFS) -DSOFTDEVICE_PRESENT -DNRF_SD_BLE_API_VERSION=7 \
  -DBLE_STACK_SUPPORT_REQD -DFLOAT_ABI_HARD -DCONFIG_GPIO_AS_PINRESET -DUSE_APP_CONFIG \
  -D__STACK_SIZE=8192 -D__HEAP_SIZE=0 \
  -DSLP_HOST_MAX_KEYS=12 -DSLP_HOST_SESSION_KEYS=4

CPU    := -mcpu=cortex-m4 -mthumb -mabi=aapcs -mfloat-abi=hard -mfpu=fpv4-sp-d16
CFLAGS := $(CPU) $(DEFS) -std=gnu99 -Os -g3 -Wall -ffunction-sections -fdata-sections -fno-strict-aliasing \
  -fno-builtin -fshort-enums $(addprefix -I,$(INC))
ASFLAGS := $(CPU) $(DEFS) -g3
LDFLAGS := $(CPU) -L$(SDK)/modules/nrfx/mdk -T$(LDSCRIPT) -Wl,--gc-sections -Wl,-Map=$(TARGET).map \
  --specs=nano.specs

SRC  := $(APP_SRC) $(SDK_SRC)
OBJ  := $(addprefix $(OUT)/obj/,$(notdir $(patsubst %.S,%.o,$(SRC:.c=.o))))
vpath %.c $(sort $(dir $(SRC)))
vpath %.S $(sort $(dir $(SRC)))

.PHONY: all clean flash flash_softdevice erase check nrfutil_flash nrfutil_flash_softdevice nrfutil_erase
all: check $(SDK_CONFIG) $(TARGET).hex
	@$(CROSS)size $(TARGET).out

check:
	@test -d "$(SDK)/components" || { echo "nRF5 SDK not found at $(SDK): make SDK=/full/path/to/nRF5_SDK_17.1.x (17.1.0 or 17.1.1)"; exit 1; }
	@test -f "$(SOFTDEVICE_HEX)" || { echo "$(SD_HEX) not in $(SDK): needs nRF5 SDK 17.1.x"; exit 1; }
	@test -f "$(SDK_CONFIG_SRC)" || { echo "SDK example config missing: $(SDK_CONFIG_SRC)"; exit 1; }
	@echo "board $(BOARD), SDK $(SDK)"

$(SDK_CONFIG):
	mkdir -p $(dir $@)
	cp "$(SDK_CONFIG_SRC)" $@

# Objects also depend on the config and this Makefile (a changed
# app_config.h must rebuild the SDK drivers), plus the headers gcc lists.
$(OUT)/obj/%.o: %.c $(SDK_CONFIG) config/app_config.h Makefile | $(OUT)/obj
	$(CROSS)gcc $(CFLAGS) -MMD -MP -c $< -o $@

-include $(OBJ:.o=.d)

$(OUT)/obj/%.o: %.S | $(OUT)/obj
	$(CROSS)gcc $(ASFLAGS) -c $< -o $@

$(OUT)/obj:
	mkdir -p $@

$(TARGET).out: $(OBJ) $(LDSCRIPT)
	$(CROSS)gcc $(LDFLAGS) $(OBJ) -lc -lnosys -lm -o $@

$(TARGET).hex: $(TARGET).out
	$(CROSS)objcopy -O ihex $< $@

flash: $(TARGET).hex
	nrfjprog -f nrf52 --program $< --sectorerase --verify
	nrfjprog -f nrf52 --reset

flash_softdevice:
	nrfjprog -f nrf52 --program "$(SOFTDEVICE_HEX)" --sectorerase --verify
	nrfjprog -f nrf52 --reset

erase:
	nrfjprog -f nrf52 --eraseall

NRFUTIL_PROG := nrfutil device program --options chip_erase_mode=ERASE_RANGES_TOUCHED_BY_FIRMWARE,verify=VERIFY_READ
nrfutil_flash: $(TARGET).hex
	$(NRFUTIL_PROG) --firmware $<
	nrfutil device reset

nrfutil_flash_softdevice:
	$(NRFUTIL_PROG) --firmware "$(SOFTDEVICE_HEX)"

nrfutil_erase:
	nrfutil device erase --all

clean:
	rm -rf $(OUT)
