/*
 * Card reader and keypad on the nRF54L15 DK lock prototype (periph_ncs.h).
 *
 * Reader: an MFRC522 module ("RC522") on SPIM00, the same portable driver
 * as the FM17550 on the lock board (drivers/fm17550.c: the FM17550 is
 * MFRC522-compatible for everything the lock uses). The DK runs from USB,
 * so the reader is polled: field on, REQA / anticollision, field off, every
 * NFC_POLL_MS. No IRQ line, no low-power card detection (the RC522 has
 * none; the lock board's FM17550 LPCD is port/efr32's job).
 *
 * Keypad: a 4x3 membrane matrix. Rows are open-drain outputs, pulled low
 * one at a time; columns are inputs with the internal pull-up, so a pressed
 * key reads low on its column while its row is low. Two equal scans in a
 * row (POLL_MS apart) make a debounced key set.
 */
#include "periph_ncs.h"

#include <string.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/kernel.h>

#include "board.h"
#include "console.h"
#include "fm17550.h"

/* ---------------- card reader ---------------- */

#define NFC_POLL_MS    250u  /* a card is read within a quarter second */
#define NFC_SAME_MS    1500u /* the same card again within this: still the same swipe */
#define NFC_FIELD_US   5000u /* card power-up after the field comes on (ISO 14443-3: 5 ms) */
#define NFC_SPI_OP     (SPI_OP_MODE_MASTER | SPI_WORD_SET(8) | SPI_TRANSFER_MSB) /* mode 0 */

#define NFC_NODE DT_NODELABEL(rc522)
static const struct spi_dt_spec nfc_spi = SPI_DT_SPEC_GET(NFC_NODE, NFC_SPI_OP);

static fm17550_t nfc;
static bool nfc_ok;
static uint32_t nfc_next;
static uint8_t last_uid[FM_UID_MAX], last_len;
static uint32_t last_seen;
static uint32_t nfc_cards;

static int spi_xfer(void *ctx, const uint8_t *tx, uint8_t *rx, size_t n)
{
    (void)ctx;
    const struct spi_buf tb = {.buf = (void *)tx, .len = n};
    const struct spi_buf rb = {.buf = rx, .len = n};
    const struct spi_buf_set txs = {.buffers = &tb, .count = 1};
    const struct spi_buf_set rxs = {.buffers = &rb, .count = 1};
    return spi_transceive_dt(&nfc_spi, &txs, &rxs);
}

static void delay_us(void *ctx, uint32_t us)
{
    (void)ctx;
    k_busy_wait(us);
}

static const fm_bus_t nfc_bus = {.xfer = spi_xfer, .delay_us = delay_us, .ctx = NULL};

static const char *chip_name(uint8_t v)
{
    switch (v) {
    case 0x91: return "MFRC522 v1.0";
    case 0x92: return "MFRC522 v2.0";
    case 0x88: return "FM17522/FM17550";
    case 0x12: return "MFRC522 clone";
    default:   return "MFRC522-compatible";
    }
}

int nfc_ncs_init(void)
{
    if (!spi_is_ready_dt(&nfc_spi)) {
        LOG("card reader: SPI not ready");
        return -ENODEV;
    }
    fm_status_t st = fm17550_init(&nfc, &nfc_bus);
    nfc_ok = st == FM_OK;
    if (nfc_ok) {
        LOG("card reader: %s (version 0x%02x) on SPIM00", chip_name(nfc.version), (unsigned)nfc.version);
    } else {
        LOG("card reader: not found (version 0x%02x): check wiring, VDD 3.3 V, external memory off",
            (unsigned)nfc.version);
    }
    return nfc_ok ? 0 : -ENODEV;
}

bool nfc_ncs_present(void) { return nfc_ok; }

bool nfc_ncs_poll(uint32_t now, uint8_t uid[10], uint8_t *len)
{
    if (!nfc_ok || (int32_t)(now - nfc_next) < 0) return false;
    nfc_next = now + NFC_POLL_MS;

    uint8_t u[FM_UID_MAX], n = 0, sak = 0;
    fm17550_field(&nfc, true);
    k_busy_wait(NFC_FIELD_US);
    fm_status_t st = fm17550_read_uid(&nfc, u, &n, &sak);
    fm17550_field(&nfc, false); /* the card resets, so a resting card answers next poll: deduplicated below */

    if (st == FM_ERR_COLL) {
        LOG("card reader: two cards in the field, present one");
        return false;
    }
    if (st != FM_OK) return false;
    bool same = n == last_len && !memcmp(u, last_uid, n) && now - last_seen < NFC_SAME_MS;
    last_seen = now;
    if (same) return false;
    memcpy(last_uid, u, n);
    last_len = n;
    memcpy(uid, u, n);
    *len = n;
    nfc_cards++;
    char hex[2 * FM_UID_MAX + 1];
    for (uint8_t i = 0; i < n; i++) {
        static const char d[] = "0123456789ABCDEF";
        hex[2 * i] = d[u[i] >> 4];
        hex[2 * i + 1] = d[u[i] & 15];
    }
    hex[2 * n] = 0;
    LOG("card %s (SAK %02x)", hex, (unsigned)sak);
    return true;
}

void nfc_ncs_status(void)
{
    if (!nfc_ok) {
        LOG("card reader: not found");
        return;
    }
    LOG("card reader: %s, polls %lu, no card %lu, errors %lu, cards %lu", chip_name(nfc.version),
        (unsigned long)nfc.reads, (unsigned long)nfc.no_card, (unsigned long)nfc.errors, (unsigned long)nfc_cards);
}

/* ---------------- 4x3 keypad ---------------- */

#define USER DT_PATH(zephyr_user)
#define KP_ROWS 4
#define KP_COLS 3

static const struct gpio_dt_spec rows[KP_ROWS] = {
    GPIO_DT_SPEC_GET_BY_IDX(USER, kp_row_gpios, 0),
    GPIO_DT_SPEC_GET_BY_IDX(USER, kp_row_gpios, 1),
    GPIO_DT_SPEC_GET_BY_IDX(USER, kp_row_gpios, 2),
    GPIO_DT_SPEC_GET_BY_IDX(USER, kp_row_gpios, 3),
};
static const struct gpio_dt_spec cols[KP_COLS] = {
    GPIO_DT_SPEC_GET_BY_IDX(USER, kp_col_gpios, 0),
    GPIO_DT_SPEC_GET_BY_IDX(USER, kp_col_gpios, 1),
    GPIO_DT_SPEC_GET_BY_IDX(USER, kp_col_gpios, 2),
};

static uint16_t kp_last_raw, kp_stable;

void keymatrix_init(void)
{
    for (int r = 0; r < KP_ROWS; r++) gpio_pin_configure_dt(&rows[r], GPIO_OUTPUT_HIGH); /* open drain: released */
    for (int c = 0; c < KP_COLS; c++) gpio_pin_configure_dt(&cols[c], GPIO_INPUT);
}

static uint16_t scan_raw(void)
{
    uint16_t bits = 0;
    for (int r = 0; r < KP_ROWS; r++) {
        gpio_pin_set_raw(rows[r].port, rows[r].pin, 0);
        k_busy_wait(20); /* membrane + 13 kOhm pull-up settle */
        for (int c = 0; c < KP_COLS; c++) {
            if (gpio_pin_get_raw(cols[c].port, cols[c].pin) == 0) bits |= (uint16_t)(1u << (r * KP_COLS + c));
        }
        gpio_pin_set_raw(rows[r].port, rows[r].pin, 1);
    }
    return bits;
}

bool keymatrix_scan(uint32_t now, uint16_t *bitmap)
{
    (void)now;
    uint16_t raw = scan_raw();
    bool settled = raw == kp_last_raw;
    kp_last_raw = raw;
    if (!settled || raw == kp_stable) return false;
    static const char map[] = BOARD_KEYMAP;
    uint16_t pressed = raw & (uint16_t)~kp_stable;
    for (int ch = 0; ch < KP_ROWS * KP_COLS; ch++) {
        if (pressed & (1u << ch)) LOG("key '%c' (row %d, column %d)", map[ch], ch / KP_COLS + 1, ch % KP_COLS + 1);
    }
    kp_stable = raw;
    *bitmap = raw;
    return true;
}
