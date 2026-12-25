/*
 * hal.h on the nRF54L15 DK (lock prototype, see board.h and the overlay):
 *   time      k_uptime (GRTC) + the Unix offset the gateway gives at
 *             AUTH_RSP / ACK
 *   clutch    LED0 (on = engaged) and, when wired, a DRV8833 driving the motor
 *   indicate  LED2 short flash (OK), LED3 long flash (denied / alarm), plus a
 *             DFPlayer voice prompt on UARTE21 when wired
 *   battery   simulated, set from the console (`batt 5200`): the DK has no
 *             4xAA pack and no divider
 *   app MAC   K_app in the software key table (crypto_host.c)
 *   NVM       Zephyr settings on ZMS, synchronous (replaces FDS of the nRF52 port)
 */
#include "hal_ncs.h"
#include "lock_nvm.h"

#include <stdio.h>
#include <string.h>
#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>
#include <zephyr/settings/settings.h>

#include "board.h"
#include "lock_voice.h"
#include "console.h"
#include "hal.h"
#include "slp/secure.h"

#define NVM_MAX 256u /* largest record (lock_ident_t) */

static uint64_t eui;
static uint32_t unix_base; /* Unix seconds at unix_ms_base */
static uint32_t unix_ms_base;
static uint16_t battery_mv = 6000;
static uint32_t flash_off_at;
static int flash_led = -1;

static const struct gpio_dt_spec leds[4] = {
    GPIO_DT_SPEC_GET(DT_ALIAS(led0), gpios),
    GPIO_DT_SPEC_GET(DT_ALIAS(led1), gpios),
    GPIO_DT_SPEC_GET(DT_ALIAS(led2), gpios),
    GPIO_DT_SPEC_GET(DT_ALIAS(led3), gpios),
};

#define USER DT_PATH(zephyr_user)
static const struct gpio_dt_spec mot_in1 = GPIO_DT_SPEC_GET(USER, mot_in1_gpios);
static const struct gpio_dt_spec mot_in2 = GPIO_DT_SPEC_GET(USER, mot_in2_gpios);
static const struct gpio_dt_spec mot_sleep = GPIO_DT_SPEC_GET(USER, mot_sleep_gpios);
static const struct device *const voice_uart = DEVICE_DT_GET(DT_ALIAS(voice_uart));

/* ---------------- time ---------------- */

uint32_t hal_millis(void) { return k_uptime_get_32(); }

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

void hal_ncs_led(int idx, bool on)
{
    if (idx >= 0 && idx < 4) (void)gpio_pin_set_dt(&leds[idx], on);
}

/* ---------------- clutch motor: DRV8833 channel A ---------------- */

int hal_clutch_drive(bool engage)
{
    hal_ncs_led(0, engage);
    gpio_pin_set_dt(&mot_sleep, 1);
    k_msleep(2); /* DRV8833 wake-up: 1 ms max */
    gpio_pin_set_dt(&mot_in1, engage);
    gpio_pin_set_dt(&mot_in2, !engage);
    k_msleep(BOARD_MOT_DRIVE_MS);
    gpio_pin_set_dt(&mot_in1, 1); /* brake (both high: slow decay) */
    gpio_pin_set_dt(&mot_in2, 1);
    k_msleep(BOARD_MOT_BRAKE_MS);
    gpio_pin_set_dt(&mot_in1, 0); /* coast, then sleep the driver */
    gpio_pin_set_dt(&mot_in2, 0);
    gpio_pin_set_dt(&mot_sleep, 0);
    LOG("clutch %s (motor %s %u ms)", engage ? "ENGAGED (door opens)" : "released", engage ? "forward" : "reverse",
        (unsigned)BOARD_MOT_DRIVE_MS);
    return 0;
}

/* ---------------- voice: DFPlayer Mini on UARTE21 (TX only) ---------------- */

#define VOICE_GAP_MS 1800u /* one prompt is about a second; no BUSY line, so pace by time */
#define VOICE_BEEP_MS 250u /* the key beep clip is under 0.1 s */
#define VOICE_QUEUE  4

static uint8_t voice_q[VOICE_QUEUE], voice_qn;
static uint32_t voice_next_at;
static uint8_t voice_vol = VOICE_DEFAULT_VOL;
static bool voice_vol_pending = true;

static void voice_send(uint8_t cmd, uint16_t arg)
{
    if (!device_is_ready(voice_uart)) return;
    uint16_t sum = (uint16_t)(0u - (0xFFu + 0x06u + cmd + 0x00u + (arg >> 8) + (arg & 0xFFu)));
    const uint8_t f[10] = {0x7E, 0xFF, 0x06, cmd, 0x00 /* no ACK */, (uint8_t)(arg >> 8), (uint8_t)arg,
                           (uint8_t)(sum >> 8), (uint8_t)sum, 0xEF};
    for (size_t i = 0; i < sizeof(f); i++) uart_poll_out(voice_uart, f[i]); /* 10.4 ms at 9600 */
}

void hal_ncs_voice(uint8_t track)
{
    if (voice_qn < VOICE_QUEUE) voice_q[voice_qn++] = track;
}

void hal_ncs_voice_volume(uint8_t vol)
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

/* Key beep: played at once (it cuts a prompt that is still playing, as the
 * user is typing), queued prompts carry on right after it. */
static void voice_beep(void)
{
    uint32_t now = hal_millis();
    if (voice_vol_pending || !device_is_ready(voice_uart)) return; /* module still reading its card */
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
        hal_ncs_voice(t);
        LOG("prompt: track %u", t);
    }
}

/* ---------------- indications ---------------- */

static bool is_unbound;

void hal_indicate(hal_indication_t ind)
{
    static const char *const name[] = {"OK", "DENIED", "LOW_BATT", "ALARM"};
    static const uint8_t track[] = {VOICE_OPEN, VOICE_DENIED, VOICE_LOW_BATT, VOICE_ALARM};
    int led = ind == HAL_IND_OK ? 2 : 3;
    uint32_t ms = ind == HAL_IND_OK ? 300u : 1000u;
    if (flash_led >= 0 && flash_led != led) hal_ncs_led(flash_led, false);
    hal_ncs_led(led, true);
    flash_led = led;
    flash_off_at = hal_millis() + ms;
    if ((unsigned)ind < 4) {
        hal_ncs_voice(track[ind]);
        if (ind == HAL_IND_OK && is_unbound) hal_ncs_voice(VOICE_UNBOUND); /* docs/provisioning.md */
    }
    LOG("indicate %s", (unsigned)ind < 4 ? name[ind] : "?");
}

void hal_ncs_poll(bool unbound)
{
    is_unbound = unbound;
    voice_poll();
    if (flash_led >= 0 && (int32_t)(hal_millis() - flash_off_at) >= 0) {
        hal_ncs_led(flash_led, false);
        flash_led = -1;
    }
    if (flash_led != 3) hal_ncs_led(3, unbound);
}

uint16_t hal_battery_mv(void) { return battery_mv; }
void hal_ncs_set_battery(uint16_t mv) { battery_mv = mv; }

/* ---------------- keys ---------------- */

void hal_ncs_set_eui(uint64_t e) { eui = e; }

int hal_app_mac(const uint8_t *msg, size_t len, uint8_t out[8])
{
    return slp_app_mac(KEY_APP, eui, msg, len, out);
}

/* ---------------- NVM: settings "lock/<key>" on ZMS ---------------- */

static void nvm_name(uint16_t key, char out[12]) { snprintf(out, 12, "lock/%04x", key); }

struct nvm_read_ctx {
    void  *data;
    size_t len;
    int    got;
};

static int nvm_read_cb(const char *key, size_t len, settings_read_cb read_cb, void *cb_arg, void *param)
{
    struct nvm_read_ctx *c = param;
    if (key && *key) return 0; /* a deeper name: not ours */
    if (len == 0) {
        c->got = -1; /* deleted */
        return 0;
    }
    uint8_t buf[NVM_MAX];
    if (len > sizeof(buf)) len = sizeof(buf);
    ssize_t n = read_cb(cb_arg, buf, len);
    if (n < 0) {
        c->got = -1;
        return 0;
    }
    size_t take = (size_t)n < c->len ? (size_t)n : c->len;
    memcpy(c->data, buf, take);
    c->got = (int)take;
    return 0;
}

int hal_nvm_read(uint16_t key, void *data, size_t len)
{
    char name[12];
    nvm_name(key, name);
    struct nvm_read_ctx c = {.data = data, .len = len, .got = -1};
    if (settings_load_subtree_direct(name, nvm_read_cb, &c) != 0) return -1;
    return c.got;
}

int hal_nvm_write(uint16_t key, const void *data, size_t len)
{
    char name[12];
    if (len > NVM_MAX) return -1;
    nvm_name(key, name);
    int err = settings_save_one(name, data, len); /* durable on return (frame counter bound) */
    if (err) LOG("flash: cannot store key 0x%04x (%d)", (unsigned)key, err);
    return err ? -1 : 0;
}

void hal_nvm_erase_all(void)
{
    /* AUTH_NO, the LOG_SEQ bound (LOCK_NVM_SYS) and the time bounds
     * (LOCK_NVM_TIME) stay: they stop old commands from being played back */
    static const uint16_t keys[] = {NVM_IDENTITY, NVM_TXCTR, NVM_BINDING, LOCK_NVM_CFG, LOCK_NVM_OTA};
    char name[12];
    for (size_t i = 0; i < ARRAY_SIZE(keys); i++) {
        nvm_name(keys[i], name);
        (void)settings_delete(name);
    }
}

/* ---------------- init ---------------- */

int hal_ncs_init(void)
{
    for (int i = 0; i < 4; i++) {
        if (!gpio_is_ready_dt(&leds[i])) return -ENODEV;
        gpio_pin_configure_dt(&leds[i], GPIO_OUTPUT_INACTIVE);
    }
    gpio_pin_configure_dt(&mot_in1, GPIO_OUTPUT_INACTIVE);
    gpio_pin_configure_dt(&mot_in2, GPIO_OUTPUT_INACTIVE);
    gpio_pin_configure_dt(&mot_sleep, GPIO_OUTPUT_INACTIVE);
    if (!device_is_ready(voice_uart)) LOG("voice UART not ready: prompts off");
    int err = settings_subsys_init();
    if (err) LOG("settings init failed (%d)", err);
    return err;
}
