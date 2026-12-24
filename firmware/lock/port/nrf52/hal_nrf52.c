/*
 * hal.h on a Nordic DK (lock prototype, see board_dk.h):
 *   time      RTC2 (32768 Hz, LF clock started by the SoftDevice) + the
 *             Unix offset the gateway gives at AUTH_RSP / ACK
 *   clutch    LED1 (on = engaged) and, when wired, a DRV8833 driving the motor
 *   indicate  LED3 short flash (OK), LED4 long flash (denied / alarm), plus a
 *             DFPlayer voice prompt when wired (nRF52840 DK)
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
#include "lock_voice.h"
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

static void wait_ms(uint32_t ms)
{
    uint32_t t = hal_millis();
    while (hal_millis() - t < ms) {
    }
}

/* ---------------- clutch motor: DRV8833 channel A ---------------- */

static void motor_init(void)
{
    nrf_gpio_pin_clear(PIN_MOT_IN1);
    nrf_gpio_pin_clear(PIN_MOT_IN2);
    nrf_gpio_pin_clear(PIN_MOT_SLEEP);
    nrf_gpio_cfg_output(PIN_MOT_IN1);
    nrf_gpio_cfg_output(PIN_MOT_IN2);
    nrf_gpio_cfg_output(PIN_MOT_SLEEP);
}

int hal_clutch_drive(bool engage)
{
    led(PIN_LED1, engage);
    nrf_gpio_pin_set(PIN_MOT_SLEEP);
    wait_ms(2); /* DRV8833 wake-up: 1 ms max */
    nrf_gpio_pin_write(PIN_MOT_IN1, engage);
    nrf_gpio_pin_write(PIN_MOT_IN2, !engage);
    wait_ms(BOARD_MOT_DRIVE_MS);
    nrf_gpio_pin_set(PIN_MOT_IN1); /* brake (both high: slow decay) */
    nrf_gpio_pin_set(PIN_MOT_IN2);
    wait_ms(BOARD_MOT_BRAKE_MS);
    nrf_gpio_pin_clear(PIN_MOT_IN1); /* coast, then sleep the driver */
    nrf_gpio_pin_clear(PIN_MOT_IN2);
    nrf_gpio_pin_clear(PIN_MOT_SLEEP);
    LOG("clutch %s (motor %s %u ms)", engage ? "ENGAGED (door opens)" : "released", engage ? "forward" : "reverse",
        (unsigned)BOARD_MOT_DRIVE_MS);
    return 0;
}

/* ---------------- voice: DFPlayer Mini on UARTE1 ---------------- */

#define VOICE_GAP_MS 1800u /* one prompt is about a second; no BUSY line, so pace by time */
#define VOICE_QUEUE  4

static uint8_t voice_q[VOICE_QUEUE], voice_qn;
static uint32_t voice_next_at;
static uint8_t voice_vol = VOICE_DEFAULT_VOL;
static bool voice_vol_pending = true;

#if defined(PIN_VOICE_TX)
static void voice_send(uint8_t cmd, uint16_t arg)
{
    static uint8_t f[10]; /* RAM: EasyDMA reads from here */
    NRF_UARTE_Type *u = NRF_UARTE1;
    if (!u->ENABLE) {
        u->PSEL.TXD = PIN_VOICE_TX;
        u->PSEL.RXD = 0xFFFFFFFFu; /* disconnected: the module's TX is not wired */
        u->PSEL.RTS = 0xFFFFFFFFu;
        u->PSEL.CTS = 0xFFFFFFFFu;
        u->BAUDRATE = 0x00275000u; /* 9600 */
        u->CONFIG = 0;
        u->ENABLE = 8;
        u->EVENTS_ENDTX = 1; /* idle */
    }
    for (uint32_t t = hal_millis(); !u->EVENTS_ENDTX && hal_millis() - t < 20u;) {
    } /* previous frame: 10 bytes take 10.4 ms */
    uint16_t sum = (uint16_t)(0u - (0xFFu + 0x06u + cmd + 0x00u + (arg >> 8) + (arg & 0xFFu)));
    f[0] = 0x7E, f[1] = 0xFF, f[2] = 0x06, f[3] = cmd, f[4] = 0x00; /* no ACK */
    f[5] = (uint8_t)(arg >> 8), f[6] = (uint8_t)arg;
    f[7] = (uint8_t)(sum >> 8), f[8] = (uint8_t)sum, f[9] = 0xEF;
    u->EVENTS_ENDTX = 0;
    u->TXD.PTR = (uint32_t)f;
    u->TXD.MAXCNT = sizeof(f);
    u->TASKS_STARTTX = 1;
}
#else
static void voice_send(uint8_t cmd, uint16_t arg) { (void)cmd, (void)arg; }
#endif

void hal_nrf52_voice(uint8_t track)
{
    if (voice_qn < VOICE_QUEUE) voice_q[voice_qn++] = track;
}

void hal_nrf52_voice_volume(uint8_t vol)
{
    voice_vol = vol > 30 ? 30 : vol;
    voice_vol_pending = true;
}

static void voice_poll(void)
{
    uint32_t now = hal_millis();
    if ((int32_t)(now - voice_next_at) < 0) return;
    if (voice_vol_pending) {
        if (now < 3000u) return; /* the module reads its TF card for 1-3 s after power-up */
        voice_send(0x06, voice_vol); /* volume 0..30 */
        voice_vol_pending = false;
        voice_next_at = now + 100u;
        return;
    }
    if (!voice_qn) return;
    uint8_t track = voice_q[0];
    memmove(voice_q, voice_q + 1, --voice_qn);
    voice_send(0x12, track); /* play /MP3/<track>.mp3 */
    voice_next_at = now + VOICE_GAP_MS;
}

#define VOICE_BEEP_MS 250u /* the key beep clip is under 0.1 s */

/* Key beep: played at once (cuts a prompt still playing: the user is
 * typing); queued prompts carry on right after it. */
static void voice_beep(void)
{
    uint32_t now = hal_millis();
    if (voice_vol_pending) return; /* module still reading its card */
    voice_send(0x12, LOCK_VOICE_KEY);
    if ((int32_t)(voice_next_at - (now + VOICE_BEEP_MS)) < 0) voice_next_at = now + VOICE_BEEP_MS;
}

void hal_prompt(hal_prompt_t p, uint8_t cred_type)
{
    if (p == HAL_PROMPT_KEY) {
        voice_beep();
        return;
    }
    uint8_t t = lock_voice_track(p, cred_type);
    if (t) {
        hal_nrf52_voice(t);
        LOG("prompt: track %u", t);
    }
}

/* ---------------- indications ---------------- */

static bool is_unbound;

void hal_indicate(hal_indication_t ind)
{
    static const char *const name[] = {"OK", "DENIED", "LOW_BATT", "ALARM"};
    static const uint8_t track[] = {VOICE_OPEN, VOICE_DENIED, VOICE_LOW_BATT, VOICE_ALARM};
    uint32_t pin = ind == HAL_IND_OK ? PIN_LED3 : PIN_LED4;
    uint32_t ms = ind == HAL_IND_OK ? 300u : 1000u;
    if (flash_pin && flash_pin != pin) led(flash_pin, false);
    led(pin, true);
    flash_pin = pin;
    flash_off_at = hal_millis() + ms;
    if ((unsigned)ind < 4) {
        hal_nrf52_voice(track[ind]);
        if (ind == HAL_IND_OK && is_unbound) hal_nrf52_voice(VOICE_UNBOUND); /* docs/provisioning.md */
    }
    LOG("indicate %s", (unsigned)ind < 4 ? name[ind] : "?");
}

void hal_nrf52_poll(bool unbound)
{
    is_unbound = unbound;
    voice_poll();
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
    motor_init();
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
