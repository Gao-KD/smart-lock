#include "lock_main_ble.h"

#include <string.h>

#include "hal.h"

static void mlog(lock_main_t *m, const char *s)
{
    if (m->hooks && m->hooks->log) m->hooks->log(m->hctx, s);
}

void lock_main_init(lock_main_t *m, const ble_node_ops_t *ops, void *ops_ctx, const lock_main_hooks_t *hooks,
                    void *hooks_ctx, uint64_t eui, slp_key_handle_t k_link, slp_key_handle_t k_app, uint32_t seed,
                    uint32_t stored_txctr, const char keymap[KP_CHANNELS], uint32_t now)
{
    memset(m, 0, sizeof(*m));
    m->hooks = hooks;
    m->hctx = hooks_ctx;
    lock_app_init(&m->app);
    ble_node_init(&m->node, ops, ops_ctx, eui, &m->app, k_link, k_app, seed, stored_txctr);
    keypad_init(&m->kp, keymap);
    m->batt_due_ms = now; /* first check right after boot */
}

void lock_main_card(lock_main_t *m, const uint8_t *uid, uint8_t len, uint32_t now)
{
    m->cards++;
    (void)lock_app_access(&m->app, SLP_CRED_CARD_UID, uid, len);
    ble_node_tick(&m->node, now); /* the access record goes up at once */
}

void lock_main_keys(lock_main_t *m, uint16_t bitmap, uint32_t now)
{
    unsigned a = keypad_on_bitmap(&m->kp, bitmap, now);
    if (a & KP_WAKE) {
        ble_node_phone_wake(&m->node, now); /* a phone key may be about to connect */
    }
    if (a & (KP_DIGIT | KP_FULL | KP_CLEAR | KP_SUBMIT)) {
        hal_prompt(HAL_PROMPT_KEY, 0); /* "di" for every key the keypad took */
    }
    if (a && m->hooks && m->hooks->keypad_feedback) {
        m->hooks->keypad_feedback(m->hctx, a);
    }
    if (a & KP_SUBMIT) {
        m->keypad_entries++;
        (void)lock_app_keypad(&m->app, m->kp.submitted, m->kp.submitted_len);
        memset(m->kp.submitted, 0, sizeof(m->kp.submitted));
        m->kp.submitted_len = 0;
    }
    if (a & KP_BELL) {
        m->bells++;
        (void)lock_app_doorbell(&m->app);
    }
    ble_node_tick(&m->node, now);
}

void lock_main_input(lock_main_t *m, lock_input_t in, bool active, uint32_t now)
{
    switch (in) {
    case LOCK_IN_DOOR:
        lock_app_door(&m->app, active);
        break;
    case LOCK_IN_DOUBLE_LOCK:
        lock_app_double_lock(&m->app, active);
        break;
    case LOCK_IN_TAMPER:
        if (active) lock_app_tamper(&m->app);
        break;
    case LOCK_IN_MECH_KEY:
        if (active) lock_app_mech_key(&m->app);
        break;
    case LOCK_IN_SETUP_KEY:
        /* 17.4: short press opens the 3 min maintenance window; held 10 s
         * (handled in lock_main_tick, while still held) is the local reset. */
        if (active && !m->setup_down) {
            m->setup_down = true;
            m->setup_long = false;
            m->setup_at = now;
        } else if (!active && m->setup_down) {
            m->setup_down = false;
            if (!m->setup_long) {
                mlog(m, "setup key: maintenance window open for 3 min");
                ble_node_maint_window(&m->node, now);
            }
        }
        break;
    }
    ble_node_tick(&m->node, now);
}

static bool app_timers_running(const lock_main_t *m)
{
    const lock_app_t *a = &m->app;
    return a->core.state == LOCK_ST_UNLOCKED || (a->door_open && !a->door_alarmed && a->cfg.door_alarm_s)
           || a->locked_out_until_ms != 0 || a->req_until_ms != 0;
}

/* The sooner of two absolute times (wrap-safe around now). */
static uint32_t earlier(uint32_t a, uint32_t b, uint32_t now)
{
    return (int32_t)(a - now) <= (int32_t)(b - now) ? a : b;
}

static void setup_long_press(lock_main_t *m, uint32_t now)
{
    m->setup_long = true;
    if (m->app.install_mode) {
        /* nothing secret on an unbound lock: clear the trial records and settings */
        lock_app_erase(&m->app, SLP_RESET_CREDS | SLP_RESET_CONFIG | SLP_RESET_LOGS);
        mlog(m, "setup key held 10 s: install mode, records and settings cleared");
    } else {
        lock_app_reset_attempt(&m->app);
        mlog(m, "setup key held 10 s: bound lock, not reset (alarm sent); maintenance window open");
    }
    ble_node_maint_window(&m->node, now);
}

uint32_t lock_main_tick(lock_main_t *m, uint32_t now)
{
    if (m->setup_down && !m->setup_long && now - m->setup_at >= LOCK_MAIN_SETUP_LONG_MS) {
        setup_long_press(m, now);
    }
    lock_app_tick(&m->app);
    unsigned a = keypad_tick(&m->kp, now);
    if (a && m->hooks && m->hooks->keypad_feedback) m->hooks->keypad_feedback(m->hctx, a);
    if ((int32_t)(now - m->batt_due_ms) >= 0) {
        (void)lock_app_battery_check(&m->app); /* ble_node_tick slows the link on CRITICAL */
        m->batt_due_ms = now + LOCK_MAIN_BATT_PERIOD_MS;
    }
    ble_node_tick(&m->node, now);

    uint32_t next = ble_node_next_wakeup(&m->node, now);
    next = earlier(next, m->batt_due_ms, now);
    if (keypad_deadline(&m->kp)) next = earlier(next, keypad_deadline(&m->kp), now);
    if (app_timers_running(m)) next = earlier(next, now + LOCK_MAIN_APP_TICK_MS, now);
    if (m->setup_down && !m->setup_long) next = earlier(next, m->setup_at + LOCK_MAIN_SETUP_LONG_MS, now);
    return (int32_t)(next - now) < 0 ? now : next;
}
