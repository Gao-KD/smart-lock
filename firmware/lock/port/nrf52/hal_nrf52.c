/*
 * hal.h on a Nordic DK (lock prototype, see board_dk.h):
 *   time      RTC2 (32768 Hz, LF clock started by the SoftDevice) + the
 *             Unix offset the gateway gives at AUTH_RSP / ACK
 *   clutch    LED1 (on = engaged)
 *   indicate  LED3 short flash (OK), LED4 long flash (denied / alarm)
 *   battery   simulated, set from the console (`batt 5200`): the DK has no
 *             4xAA pack and no divider
 *   app MAC   K_app in the software key table (crypto_host.c)
 *   NVM       FDS records, written synchronously from the main loop
 */
#include "hal_nrf52.h"

#include <string.h>

#include "app_error.h"
#include "board_dk.h"
#include "console.h"
#include "fds.h"
#include "hal.h"
#include "nrf.h"
#include "nrf_gpio.h"
#include "nrf_sdh.h"
#include "slp/secure.h"

#define FILE_LOCK  0x4C4Bu /* "LK" */
#define NVM_MAX    256u    /* largest record (lock_ident_t) */

static uint64_t eui;
static uint32_t unix_base;   /* Unix seconds at unix_ms_base */
static uint32_t unix_ms_base;
static uint16_t battery_mv = 6000;
static uint32_t flash_off_at, flash_pin;
static volatile bool fds_ready;
static volatile int fds_busy;

/* ---------------- time ---------------- */

uint32_t hal_millis(void)
{
    static uint32_t last;
    static uint64_t ticks;
    uint32_t now = NRF_RTC2->COUNTER;
    ticks += (now - last) & 0xFFFFFFu; /* called far more often than the 512 s wrap */
    last = now;
    return (uint32_t)((ticks * 1000u) >> 15);
}

uint32_t hal_unix_time(void)
{
    if (!unix_base) return 0;
    return unix_base + (hal_millis() - unix_ms_base) / 1000u;
}

void hal_set_unix_time(uint32_t unix_s)
{
    unix_base = unix_s;
    unix_ms_base = hal_millis();
}

/* ---------------- outputs ---------------- */

static void led(uint32_t pin, bool on) { nrf_gpio_pin_write(pin, on ? 0 : 1); } /* DK LEDs: active low */

int hal_clutch_drive(bool engage)
{
    led(PIN_LED1, engage);
    LOG("clutch %s", engage ? "ENGAGED (door opens)" : "released");
    return 0;
}

void hal_indicate(hal_indication_t ind)
{
    static const char *const name[] = {"OK", "DENIED", "LOW_BATT", "ALARM"};
    uint32_t pin = ind == HAL_IND_OK ? PIN_LED3 : PIN_LED4;
    uint32_t ms = ind == HAL_IND_OK ? 300u : 1000u;
    if (flash_pin && flash_pin != pin) led(flash_pin, false);
    led(pin, true);
    flash_pin = pin;
    flash_off_at = hal_millis() + ms;
    LOG("indicate %s", (unsigned)ind < 4 ? name[ind] : "?");
}

void hal_nrf52_poll(bool unbound)
{
    if (flash_pin && (int32_t)(hal_millis() - flash_off_at) >= 0) {
        led(flash_pin, false);
        flash_pin = 0;
    }
    if (flash_pin != PIN_LED4) led(PIN_LED4, unbound);
}

uint16_t hal_battery_mv(void) { return battery_mv; }
void hal_nrf52_set_battery(uint16_t mv) { battery_mv = mv; }

/* ---------------- keys ---------------- */

void hal_nrf52_set_eui(uint64_t e) { eui = e; }

int hal_app_mac(const uint8_t *msg, size_t len, uint8_t out[8])
{
    return slp_app_mac(KEY_APP, eui, msg, len, out);
}

/* ---------------- NVM (FDS) ---------------- */

static void fds_evt(fds_evt_t const *e)
{
    switch (e->id) {
    case FDS_EVT_INIT:
        fds_ready = e->result == NRF_SUCCESS;
        break;
    case FDS_EVT_WRITE:
    case FDS_EVT_UPDATE:
    case FDS_EVT_DEL_RECORD:
    case FDS_EVT_DEL_FILE:
    case FDS_EVT_GC:
        if (fds_busy > 0) fds_busy--;
        if (e->result != NRF_SUCCESS) LOG("flash operation failed: %lu", (unsigned long)e->result);
        break;
    default:
        break;
    }
}

/* Only from the main loop: SoftDevice events polled here are queued by
 * ble_periph.c, never handed to the lock logic from inside this wait. */
static void wait_idle(void)
{
    while (fds_busy > 0) nrf_sdh_evts_poll();
}

void hal_nrf52_init(void)
{
    nrf_gpio_cfg_output(PIN_LED1);
    nrf_gpio_cfg_output(PIN_LED2);
    nrf_gpio_cfg_output(PIN_LED3);
    nrf_gpio_cfg_output(PIN_LED4);
    led(PIN_LED1, false);
    led(PIN_LED2, false);
    led(PIN_LED3, false);
    led(PIN_LED4, false);
    NRF_RTC2->PRESCALER = 0; /* RTC0 belongs to the SoftDevice */
    NRF_RTC2->TASKS_START = 1;
    APP_ERROR_CHECK(fds_register(fds_evt));
    APP_ERROR_CHECK(fds_init());
    while (!fds_ready) nrf_sdh_evts_poll();
    fds_stat_t st;
    if (fds_stat(&st) == NRF_SUCCESS && st.dirty_records > 8) {
        fds_busy++;
        if (fds_gc() != NRF_SUCCESS) fds_busy--;
        wait_idle();
    }
}

static bool find(uint16_t key, fds_record_desc_t *d)
{
    fds_find_token_t tok;
    memset(&tok, 0, sizeof(tok));
    return fds_record_find(FILE_LOCK, (uint16_t)(key + 1u), d, &tok) == NRF_SUCCESS;
}

int hal_nvm_write(uint16_t key, const void *data, size_t len)
{
    static uint32_t buf[(NVM_MAX + 4 + 3) / 4]; /* length word + data, static until written */
    if (len > NVM_MAX) return -1;
    wait_idle();
    memset(buf, 0, sizeof(buf));
    buf[0] = (uint32_t)len;
    memcpy(buf + 1, data, len);
    fds_record_t r = {.file_id = FILE_LOCK,
                      .key = (uint16_t)(key + 1u),
                      .data = {.p_data = buf, .length_words = (uint32_t)(1 + (len + 3) / 4)}};
    for (int attempt = 0; attempt < 2; attempt++) {
        fds_record_desc_t d;
        ret_code_t err = find(key, &d) ? fds_record_update(&d, &r) : fds_record_write(NULL, &r);
        if (err == NRF_SUCCESS) {
            fds_busy++;
            wait_idle(); /* durable before the caller goes on (frame counter bound) */
            return 0;
        }
        if (err != FDS_ERR_NO_SPACE_IN_FLASH) break;
        fds_busy++;
        if (fds_gc() != NRF_SUCCESS) fds_busy--;
        wait_idle();
    }
    LOG("flash: cannot store key 0x%04x", (unsigned)key);
    return -1;
}

int hal_nvm_read(uint16_t key, void *data, size_t len)
{
    fds_record_desc_t d;
    fds_flash_record_t fr;
    if (!find(key, &d) || fds_record_open(&d, &fr) != NRF_SUCCESS) return -1;
    const uint32_t *w = fr.p_data;
    size_t have = fr.p_header->length_words * 4u;
    int ret = -1;
    if (have >= 4 && w[0] <= have - 4) {
        size_t n = len < w[0] ? len : w[0];
        memcpy(data, w + 1, n);
        ret = (int)n;
    }
    (void)fds_record_close(&d);
    return ret;
}

void hal_nvm_erase_all(void)
{
    wait_idle();
    fds_busy++;
    if (fds_file_delete(FILE_LOCK) != NRF_SUCCESS) fds_busy--;
    wait_idle();
    fds_busy++;
    if (fds_gc() != NRF_SUCCESS) fds_busy--;
    wait_idle();
}
