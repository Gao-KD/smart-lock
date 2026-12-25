/*
 * Overrides of the SDK's sdk_config.h (nRF5 SDK 17.1.x, built with
 * -DUSE_APP_CONFIG). The Makefile copies sdk_config.h from
 * examples/ble_central/ble_app_multilink_central/<board>/<softdevice>/config/
 * (pca10040/s132 or pca10056/s140); everything this firmware depends on is
 * set here, the same for both chips unless marked.
 */
#ifndef APP_CONFIG_H
#define APP_CONFIG_H

/* No nrf_log: the firmware prints on its own console (console.c). */
#define NRF_LOG_ENABLED 0

/* ---- SoftDevice S132/S140 v7.2.0: central only, GW_MAX_CONNS links (15 on nRF52832, 20 on nRF52840) ---- */
#define NRF_SDH_ENABLED 1
#define NRF_SDH_BLE_ENABLED 1
#define NRF_SDH_SOC_ENABLED 1
#define NRF_SDH_DISPATCH_MODEL 2 /* polled from the main loop: single-threaded engine */
#ifdef BOARD_SL_GW_A
/* E73 has the HF crystal only. Calibrate LFRC per S140 nrf_sdm.h. */
#define NRF_SDH_CLOCK_LF_SRC 0
#define NRF_SDH_CLOCK_LF_RC_CTIV 16
#define NRF_SDH_CLOCK_LF_RC_TEMP_CTIV 2
#define NRF_SDH_CLOCK_LF_ACCURACY 1 /* 500 ppm */
#else
#define NRF_SDH_CLOCK_LF_SRC 1   /* 32.768 kHz crystal (DK and production board) */
#define NRF_SDH_CLOCK_LF_RC_CTIV 0
#define NRF_SDH_CLOCK_LF_RC_TEMP_CTIV 0
#define NRF_SDH_CLOCK_LF_ACCURACY 7 /* 20 ppm */
#endif
#define NRF_SDH_BLE_PERIPHERAL_LINK_COUNT 0
#ifndef GW_MAX_CONNS
#define GW_MAX_CONNS 15
#endif
#define NRF_SDH_BLE_CENTRAL_LINK_COUNT GW_MAX_CONNS /* Makefile LINKS */
#define NRF_SDH_BLE_TOTAL_LINK_COUNT GW_MAX_CONNS
#define NRF_SDH_BLE_GAP_EVENT_LENGTH 3      /* 3.75 ms per link per interval: 20 x 3.75 = 75 < 100 ms */
#define NRF_SDH_BLE_GATT_MAX_MTU_SIZE 131   /* one SLP frame (<= 127 B) per GATT value */
#define NRF_SDH_BLE_GAP_DATA_LENGTH 135
#define NRF_SDH_BLE_GATTS_ATTR_TAB_SIZE 248 /* minimum: the gateway has no GATT server of its own */
#define NRF_SDH_BLE_VS_UUID_COUNT 1
#define NRF_SDH_BLE_SERVICE_CHANGED 0
#define NRF_SDH_BLE_OBSERVER_PRIO_LEVELS 4
#define NRF_SDH_BLE_STACK_OBSERVER_PRIO 0
#define NRF_SDH_SOC_OBSERVER_PRIO_LEVELS 2
#define NRF_SDH_SOC_STACK_OBSERVER_PRIO 0
#define NRF_SDH_REQ_OBSERVER_PRIO_LEVELS 2
#define NRF_SDH_STATE_OBSERVER_PRIO_LEVELS 2
#define NRF_SDH_STACK_OBSERVER_PRIO_LEVELS 2
#define CLOCK_CONFIG_STATE_OBSERVER_PRIO 0
#define POWER_CONFIG_STATE_OBSERVER_PRIO 0
#define RNG_CONFIG_STATE_OBSERVER_PRIO 0

/* ---- flash: FDS over the SoftDevice ---- */
#define FDS_ENABLED 1
#if defined(NRF52840_XXAA)
#define FDS_VIRTUAL_PAGES 4 /* 3 data + swap: a 3.75 KB lock list can be rewritten next to the others */
#else
#define FDS_VIRTUAL_PAGES 3
#endif
#define FDS_VIRTUAL_PAGE_SIZE 1024 /* words: 4 KB, holds a 3 KB lock list */
#define FDS_VIRTUAL_PAGES_RESERVED 0
#define FDS_BACKEND 2 /* NRF_FSTORAGE_SD */
#define FDS_OP_QUEUE_SIZE 4
#define FDS_CRC_CHECK_ON_READ 1
#define FDS_CRC_CHECK_ON_WRITE 0
#define FDS_MAX_USERS 2
#define NRF_FSTORAGE_ENABLED 1
#define NRF_FSTORAGE_PARAM_CHECK_DISABLED 0
#define NRF_FSTORAGE_SD_QUEUE_SIZE 4
#define NRF_FSTORAGE_SD_MAX_RETRIES 8
#define NRF_FSTORAGE_SD_MAX_WRITE_SIZE 4096
#define CRC16_ENABLED 1

/* ---- SPIM0 for the W5500 (legacy nrf_drv_spi names: apply_old_config.h maps them) ---- */
#define SPI_ENABLED 1
#define SPI0_ENABLED 1
#define SPI0_USE_EASY_DMA 1
#define SPI1_ENABLED 0
#define SPI2_ENABLED 0
#define SPI_DEFAULT_CONFIG_IRQ_PRIORITY 6
#define NRFX_SPIM_ENABLED 1
#define NRFX_SPIM0_ENABLED 1
#define NRFX_SPIM_DEFAULT_CONFIG_IRQ_PRIORITY 6
#define PERIPHERAL_RESOURCE_SHARING_ENABLED 0
#define TWI_ENABLED 0 /* TWI0 would share SPIM0's registers */

/* ---- UART0: console on the DK's virtual COM port ---- */
#define UART_ENABLED 1
#define UART0_ENABLED 1
#define UART_EASY_DMA_SUPPORT 1
#define UART_LEGACY_SUPPORT 0 /* UARTE only: with the legacy UART driver too, both define UARTE0_UART0_IRQHandler */
#define UART0_CONFIG_USE_EASY_DMA 1
#define UART_DEFAULT_CONFIG_IRQ_PRIORITY 6
#define NRFX_UARTE_ENABLED 1
#define NRFX_UARTE0_ENABLED 1
#define NRFX_UART_ENABLED 0
#define NRFX_UART0_ENABLED 0
#define APP_UART_ENABLED 1
#define APP_UART_DRIVER_INSTANCE 0
#define APP_FIFO_ENABLED 1

#define NRF_STRERROR_ENABLED 1
#define NRF_SECTION_ITER_ENABLED 1
#define APP_TIMER_ENABLED 0 /* the firmware reads RTC2 itself */
#define BSP_BTN_BLE_ENABLED 0

#endif
