# nRF52832 gateway firmware (nRF52 DK PCA10040 + W5500), arm-none-eabi-gcc.
#
#   make SDK=~/nRF5_SDK_17.1.0_ddde560 IOLIB=~/ioLibrary_Driver
#   make flash_softdevice        # once per board: S132 v7.2.0
#   make flash                   # the gateway
#   make erase                   # everything, including provisioning
#
# docs/gateway/nrf52-w5500.md has the full steps.

SDK    ?= $(HOME)/nRF5_SDK_17.1.0_ddde560
# BLE links (locks connected at once). 15 fits the 64 KB RAM with margin;
# see docs/gateway/nrf52-w5500.md before raising it.
LINKS  ?= 15
IOLIB  ?= $(HOME)/ioLibrary_Driver
CROSS  ?= arm-none-eabi-
ROOT   := ../../../..
OUT    := build
TARGET := $(OUT)/smartlock_gw_nrf52

SOFTDEVICE_HEX := $(SDK)/components/softdevice/s132/hex/s132_nrf52_7.2.0_softdevice.hex
SDK_CONFIG_SRC := $(SDK)/examples/ble_central/ble_app_multilink_central/pca10040/s132/config/sdk_config.h

APP_SRC := \
  main.c ble_central.c eth_w5500.c storage.c cli.c console.c \
  $(ROOT)/firmware/gateway/core/gw.c \
  $(ROOT)/firmware/gateway/core/gw_app.c \
  $(ROOT)/firmware/gateway/core/gw_json.c \
  $(ROOT)/firmware/gateway/core/mqtt.c \
  $(ROOT)/firmware/gateway/core/outbox.c \
  $(ROOT)/common/slp/src/app.c \
  $(ROOT)/common/slp/src/ble.c \
  $(ROOT)/common/slp/src/frame.c \
  $(ROOT)/common/slp/src/secure.c \
  $(ROOT)/common/slp/src/security.c \
  $(ROOT)/common/slp/src/slot.c \
  $(ROOT)/common/slp/port/host/crypto_host.c

SDK_SRC := \
  $(SDK)/modules/nrfx/mdk/gcc_startup_nrf52.S \
  $(SDK)/modules/nrfx/mdk/system_nrf52.c \
  $(SDK)/components/libraries/util/app_error.c \
  $(SDK)/components/libraries/util/app_error_handler_gcc.c \
  $(SDK)/components/libraries/util/app_error_weak.c \
  $(SDK)/components/libraries/util/app_util_platform.c \
  $(SDK)/components/libraries/util/nrf_assert.c \
  $(SDK)/components/libraries/atomic/nrf_atomic.c \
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
  $(SDK)/integration/nrfx/legacy/nrf_drv_spi.c \
  $(SDK)/integration/nrfx/legacy/nrf_drv_uart.c \
  $(SDK)/modules/nrfx/drivers/src/nrfx_spim.c \
  $(SDK)/modules/nrfx/drivers/src/nrfx_uart.c \
  $(SDK)/modules/nrfx/drivers/src/nrfx_uarte.c \
  $(SDK)/modules/nrfx/soc/nrfx_atomic.c

IOLIB_SRC := \
  $(IOLIB)/Ethernet/wizchip_conf.c \
  $(IOLIB)/Ethernet/socket.c \
  $(IOLIB)/Ethernet/W5500/w5500.c \
  $(IOLIB)/Internet/DHCP/dhcp.c

INC := \
  . config \
  $(ROOT)/firmware/gateway/core \
  $(ROOT)/common/slp/include \
  $(IOLIB)/Ethernet $(IOLIB)/Ethernet/W5500 $(IOLIB)/Internet/DHCP \
  $(SDK)/components/softdevice/s132/headers \
  $(SDK)/components/softdevice/s132/headers/nrf52 \
  $(SDK)/components/softdevice/common \
  $(SDK)/components/libraries/util \
  $(SDK)/components/libraries/atomic \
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
  $(SDK)/components/toolchain/cmsis/include \
  $(SDK)/components/boards \
  $(SDK)/integration/nrfx \
  $(SDK)/integration/nrfx/legacy \
  $(SDK)/modules/nrfx \
  $(SDK)/modules/nrfx/hal \
  $(SDK)/modules/nrfx/mdk \
  $(SDK)/modules/nrfx/drivers/include \
  $(SDK)/modules/nrfx/soc

DEFS := -DNRF52832_XXAA -DNRF52 -DNRF52_PAN_74 -DS132 -DSOFTDEVICE_PRESENT -DNRF_SD_BLE_API_VERSION=7 \
  -DBLE_STACK_SUPPORT_REQD -DFLOAT_ABI_HARD -DCONFIG_GPIO_AS_PINRESET -DUSE_APP_CONFIG \
  -D__STACK_SIZE=4096 -D__HEAP_SIZE=1024 \
  -D_WIZCHIP_=W5500 \
  -DGW_MAX_CONNS=$(LINKS) -DSLP_HOST_MAX_KEYS=28 -DSLP_HOST_SESSION_KEYS=2 -DGW_OUTBOX_BYTES=4096

CPU    := -mcpu=cortex-m4 -mthumb -mabi=aapcs -mfloat-abi=hard -mfpu=fpv4-sp-d16
CFLAGS := $(CPU) $(DEFS) -std=gnu99 -Os -g3 -Wall -ffunction-sections -fdata-sections -fno-strict-aliasing \
  -fno-builtin -fshort-enums $(addprefix -I,$(INC))
ASFLAGS := $(CPU) $(DEFS) -g3
LDFLAGS := $(CPU) -L$(SDK)/modules/nrfx/mdk -Tgw_nrf52.ld -Wl,--gc-sections -Wl,-Map=$(TARGET).map \
  --specs=nano.specs

SRC  := $(APP_SRC) $(SDK_SRC) $(IOLIB_SRC)
OBJ  := $(addprefix $(OUT)/obj/,$(notdir $(patsubst %.S,%.o,$(SRC:.c=.o))))
vpath %.c $(sort $(dir $(SRC)))
vpath %.S $(sort $(dir $(SRC)))

.PHONY: all clean flash flash_softdevice erase check
all: check config/sdk_config.h $(TARGET).hex
	@$(CROSS)size $(TARGET).out

check:
	@test -d "$(SDK)/components" || { echo "nRF5 SDK 17.1.0 not found: make SDK=/path/to/nRF5_SDK_17.1.0_ddde560"; exit 1; }
	@test -f "$(IOLIB)/Ethernet/socket.c" || { echo "WIZnet ioLibrary_Driver not found: make IOLIB=/path/to/ioLibrary_Driver"; exit 1; }

config/sdk_config.h:
	cp "$(SDK_CONFIG_SRC)" $@

$(OUT)/obj/%.o: %.c config/sdk_config.h | $(OUT)/obj
	$(CROSS)gcc $(CFLAGS) -c $< -o $@

$(OUT)/obj/%.o: %.S | $(OUT)/obj
	$(CROSS)gcc $(ASFLAGS) -c $< -o $@

$(OUT)/obj:
	mkdir -p $@

$(TARGET).out: $(OBJ) gw_nrf52.ld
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

clean:
	rm -rf $(OUT)
