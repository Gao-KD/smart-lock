#include "ble_link.h"

#include <string.h>

static bool after(uint32_t now, uint32_t t) { return (int32_t)(now - t) >= 0; }

static uint8_t bound_roles(const ble_link_t *l)
{
    uint8_t m = 0;
    for (uint8_t i = 0; i < l->ngw; i++) {
        m |= l->gw[i].role;
    }
    return m;
}

/* Roles allowed to connect at `now` while advertising. */
static uint8_t allowed(const ble_link_t *l, uint32_t now)
{
    uint8_t roles = bound_roles(l);
    if (!(roles & SLB_ROLE_PRIMARY) || !(roles & SLB_ROLE_BACKUP)) {
        return roles; /* nobody to prefer */
    }
    return after(now, l->window_until_ms) ? (uint8_t)(SLB_ROLE_PRIMARY | SLB_ROLE_BACKUP)
                                          : (uint8_t)SLB_ROLE_PRIMARY;
}

static uint16_t adv_interval(const ble_link_t *l, uint32_t now)
{
    uint32_t t = now - l->adv_since_ms;
    if (t < SLB_ADV_FAST_FOR_MS) {
        return SLB_ADV_FAST_MS;
    }
    if (t < SLB_ADV_MID_UNTIL_MS) {
        return l->low_batt ? SLB_ADV_SLOW_MS : SLB_ADV_MID_MS;
    }
    return l->low_batt ? SLB_ADV_LOW_BATT_MS : SLB_ADV_SLOW_MS;
}

static void set_params(ble_link_t *l)
{
    l->conn_interval_ms = SLB_CONN_INTERVAL_MS;
    l->conn_latency = l->low_batt ? SLB_CONN_LATENCY_LOW : SLB_CONN_LATENCY;
    l->supervision_ms = l->low_batt ? SLB_SUPERVISION_LOW_MS : SLB_SUPERVISION_MS;
}

/* Recomputes the advertising settings; ADV action when they changed. */
static unsigned refresh_adv(ble_link_t *l, uint32_t now)
{
    uint16_t ms;
    uint8_t al;
    if (l->phone_only) return 0;
    if (l->state == BLE_LS_UNBOUND) {
        /* install mode: anyone may connect, only K_link holders pass AUTH */
        ms = after(now, l->install_until) ? SLB_ADV_INSTALL_IDLE_MS : SLB_ADV_INSTALL_MS;
        al = SLB_ALLOW_PHONE;
    } else if (l->state == BLE_LS_ADV) {
        ms = adv_interval(l, now);
        al = allowed(l, now);
    } else {
        return 0;
    }
    if (ms == l->adv_ms && al == l->allow) {
        return 0;
    }
    l->adv_ms = ms;
    l->allow = al;
    return BLE_ACT_ADV;
}

static unsigned start_adv(ble_link_t *l, uint32_t now, uint32_t window_ms)
{
    l->state = l->ngw ? BLE_LS_ADV : BLE_LS_UNBOUND;
    l->cur = -1;
    l->adv_since_ms = now;
    l->window_until_ms = now + window_ms;
    l->adv_ms = 0;
    l->allow = 0;
    l->install = false;
    return refresh_adv(l, now) | BLE_ACT_ADV;
}

void ble_link_init(ble_link_t *l)
{
    memset(l, 0, sizeof(*l));
    l->cur = -1;
    set_params(l);
}

void ble_link_install_peer(ble_link_t *l, uint64_t gw_eui)
{
    if (l->install && l->cur == 0) {
        l->gw[0].eui = gw_eui;
    }
}

unsigned ble_link_install_wake(ble_link_t *l, uint32_t now)
{
    l->install_until = now + SLB_INSTALL_WINDOW_MS;
    return l->state == BLE_LS_UNBOUND ? refresh_adv(l, now) : 0;
}

unsigned ble_link_bind(ble_link_t *l, const ble_gw_t *gws, uint8_t n, uint32_t now)
{
    if (n > SLB_MAX_GW) {
        n = SLB_MAX_GW;
    }
    uint64_t peer = l->cur >= 0 ? l->gw[l->cur].eui : 0;
    if (n == 0 && l->ngw == 0 && l->state == BLE_LS_UNBOUND && l->adv_ms) {
        return 0; /* already in install mode */
    }
    if (n == 0) {
        l->install_until = now + SLB_INSTALL_WINDOW_MS; /* boot without binding */
    }
    if (n) memcpy(l->gw, gws, n * sizeof(ble_gw_t));
    l->ngw = n;
    l->install = false;
    if (l->state == BLE_LS_CONNECTED || l->state == BLE_LS_READY) {
        for (uint8_t i = 0; i < n; i++) {
            if (l->gw[i].eui == peer) {
                l->cur = (int8_t)i; /* still bound: keep the link */
                return 0;
            }
        }
        l->cur = -1;
        return BLE_ACT_DISCONNECT;
    }
    /* boot / new binding: short primary head start, so a building-wide power
     * restore (gateways and locks booting together) lands on the primaries */
    return start_adv(l, now, SLB_RETURN_WINDOW_MS);
}

unsigned ble_link_on_connect(ble_link_t *l, const uint8_t addr[6], uint32_t now,
                             const uint8_t challenge[SLB_CHALLENGE_LEN])
{
    if (l->state == BLE_LS_UNBOUND && l->ngw == 0 && l->adv_ms) {
        /* install mode: provisional gateway, EUI from its AUTH_RSP */
        memset(&l->gw[0], 0, sizeof(l->gw[0]));
        memcpy(l->gw[0].addr, addr, 6);
        l->gw[0].role = SLB_ROLE_PRIMARY;
        l->install = true;
        l->state = BLE_LS_CONNECTED;
        l->cur = 0;
        l->conn_at_ms = now;
        l->adv_ms = 0;
        l->connects++;
        memcpy(l->challenge, challenge, SLB_CHALLENGE_LEN);
        return BLE_ACT_ADV | BLE_ACT_SEND_AUTH;
    }
    int8_t idx = -1;
    for (uint8_t i = 0; i < l->ngw; i++) {
        if (memcmp(l->gw[i].addr, addr, 6) == 0) {
            idx = (int8_t)i;
        }
    }
    /* The controller's filter accept list should already stop strangers;
     * this also enforces the primary window for the backup. */
    if (l->state != BLE_LS_ADV || idx < 0 || !(l->gw[idx].role & allowed(l, now))) {
        l->rejected++;
        return BLE_ACT_DISCONNECT;
    }
    l->state = BLE_LS_CONNECTED;
    l->cur = idx;
    l->conn_at_ms = now;
    l->adv_ms = 0;
    l->connects++;
    if (l->gw[idx].role == SLB_ROLE_BACKUP) {
        l->backup_takeovers++;
    }
    memcpy(l->challenge, challenge, SLB_CHALLENGE_LEN);
    return BLE_ACT_ADV | BLE_ACT_SEND_AUTH; /* ADV with adv_ms 0: stop advertising */
}

unsigned ble_link_on_auth_ok(ble_link_t *l, uint32_t now)
{
    if (l->state != BLE_LS_CONNECTED) {
        return 0;
    }
    l->state = BLE_LS_READY;
    l->ready_at_ms = now;
    l->returning = false;
    set_params(l);
    unsigned act = BLE_ACT_READY | BLE_ACT_CONN_PARAMS;
    if (l->lost || l->ever_ready) {
        act |= BLE_ACT_RECONNECTED;
    }
    l->ever_ready = true;
    l->lost = false;
    return act;
}

unsigned ble_link_on_disconnect(ble_link_t *l, uint32_t now)
{
    if (l->state == BLE_LS_UNBOUND || l->state == BLE_LS_ADV) {
        return 0;
    }
    if (l->state == BLE_LS_READY) {
        l->lost = true;
    }
    l->disconnects++;
    return start_adv(l, now, l->returning ? SLB_RETURN_WINDOW_MS : SLB_PRIMARY_WINDOW_MS);
}

unsigned ble_link_on_release(ble_link_t *l, uint32_t now)
{
    (void)now;
    if (l->state != BLE_LS_READY && l->state != BLE_LS_CONNECTED) {
        return 0;
    }
    l->returning = true;
    l->returns++;
    return BLE_ACT_DISCONNECT;
}

unsigned ble_link_tick(ble_link_t *l, uint32_t now, bool idle)
{
    switch (l->state) {
    case BLE_LS_CONNECTED:
        if (now - l->conn_at_ms >= SLB_AUTH_TIMEOUT_MS) {
            l->auth_fail++;
            return BLE_ACT_DISCONNECT;
        }
        return 0;
    case BLE_LS_READY:
        if (idle && l->cur >= 0 && l->gw[l->cur].role == SLB_ROLE_BACKUP &&
            (bound_roles(l) & SLB_ROLE_PRIMARY) && now - l->ready_at_ms >= SLB_BACKUP_RETURN_MS) {
            l->returning = true;
            l->returns++;
            return BLE_ACT_DISCONNECT;
        }
        return 0;
    case BLE_LS_ADV:
    case BLE_LS_UNBOUND:
        return refresh_adv(l, now);
    default:
        return 0;
    }
}

unsigned ble_link_set_low_battery(ble_link_t *l, bool low, uint32_t now)
{
    if (l->low_batt == low) {
        return 0;
    }
    l->low_batt = low;
    set_params(l);
    if (l->state == BLE_LS_READY) {
        return BLE_ACT_CONN_PARAMS;
    }
    if (l->state == BLE_LS_ADV) {
        l->adv_ms = 0; /* flags changed too: re-advertise */
        return refresh_adv(l, now) | BLE_ACT_ADV;
    }
    return 0;
}

uint8_t ble_link_adv_flags(const ble_link_t *l)
{
    uint8_t f = 0;
    if (l->allow & SLB_ROLE_BACKUP) {
        f |= SLB_ADV_F_ANY;
    }
    if (l->returning) {
        f |= SLB_ADV_F_RETURN;
    }
    if (l->low_batt) {
        f |= SLB_ADV_F_LOW_BATT;
    }
    if (l->ngw == 0 && !l->phone_only) {
        f |= SLB_ADV_F_UNBOUND;
    }
    return f;
}

const ble_gw_t *ble_link_peer(const ble_link_t *l)
{
    return l->cur >= 0 && (l->state == BLE_LS_CONNECTED || l->state == BLE_LS_READY) ? &l->gw[l->cur] : NULL;
}

uint32_t ble_link_next_deadline(const ble_link_t *l, uint32_t now)
{
    switch (l->state) {
    case BLE_LS_CONNECTED:
        return l->conn_at_ms + SLB_AUTH_TIMEOUT_MS;
    case BLE_LS_ADV: {
        uint32_t t = now + 3600000u;
        uint32_t marks[3] = { l->adv_since_ms + SLB_ADV_FAST_FOR_MS, l->adv_since_ms + SLB_ADV_MID_UNTIL_MS,
                              l->window_until_ms };
        for (int i = 0; i < 3; i++) {
            if (!after(now, marks[i]) && (int32_t)(marks[i] - t) < 0) {
                t = marks[i];
            }
        }
        return t;
    }
    case BLE_LS_READY:
        if (l->cur >= 0 && l->gw[l->cur].role == SLB_ROLE_BACKUP) {
            return l->ready_at_ms + SLB_BACKUP_RETURN_MS;
        }
        return now + 3600000u;
    case BLE_LS_UNBOUND:
        if (l->adv_ms && !after(now, l->install_until)) {
            return l->install_until;
        }
        return now + 3600000u;
    default:
        return now + 3600000u;
    }
}
