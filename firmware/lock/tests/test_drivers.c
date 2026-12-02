/* FM17550 reader driver against a simulated MFRC522-compatible chip and
 * ISO 14443A card; keypad entry state machine. */
#include <string.h>

#include "fm17550.h"
#include "keypad.h"
#include "unit.h"

/* ---------------- simulated reader + card ---------------- */

typedef struct {
    uint8_t regs[64];
    uint8_t fifo[64];
    uint8_t fifo_n, fifo_r;
    bool    card;       /* a card in the field */
    bool    second;     /* a second card: collisions */
    bool    halted;
    int     card_state; /* 0 idle, 1 ready (after REQA), 2 ready level 2, 3 active */
    uint8_t uid[7];
    uint8_t uid_len;
    int     transceives;
} simchip_t;

static simchip_t chip;

static void push(const uint8_t *d, size_t n)
{
    memcpy(chip.fifo, d, n);
    chip.fifo_n = (uint8_t)n;
    chip.fifo_r = 0;
}

static void with_crc(uint8_t *d, size_t n)
{
    uint16_t c = fm_crc_a(d, n);
    d[n] = (uint8_t)c;
    d[n + 1] = (uint8_t)(c >> 8);
}

/* The card's answer to one frame (bits = valid bits of the last byte). */
static void card_rx(const uint8_t *f, size_t n, uint8_t bits)
{
    bool field = (chip.regs[FM_REG_TXCONTROL] & 3) == 3;
    chip.transceives++;
    chip.fifo_n = chip.fifo_r = 0;
    chip.regs[FM_REG_ERROR] = 0;
    uint8_t r[8];
    if (!field || !chip.card) goto timeout;
    if (n == 1 && bits == 7 && (f[0] == PICC_WUPA || (f[0] == PICC_REQA && !chip.halted))) {
        chip.halted = false;
        chip.card_state = 1;
        r[0] = chip.uid_len == 7 ? 0x44 : 0x04;
        r[1] = 0;
        push(r, 2);
        goto rx;
    }
    if (n == 2 && f[1] == 0x20 && (f[0] == PICC_SEL_CL1 || f[0] == PICC_SEL_CL2)) {
        if (chip.second) {
            chip.regs[FM_REG_ERROR] = 0x08; /* CollErr */
            goto rx;
        }
        const uint8_t *u = chip.uid;
        uint8_t b[4];
        if (f[0] == PICC_SEL_CL1 && chip.uid_len == 7) {
            b[0] = PICC_CT;
            memcpy(b + 1, chip.uid, 3);
            u = b;
        } else if (f[0] == PICC_SEL_CL2) {
            u = chip.uid + 3;
        }
        memcpy(r, u, 4);
        r[4] = (uint8_t)(r[0] ^ r[1] ^ r[2] ^ r[3]);
        push(r, 5);
        goto rx;
    }
    if (n == 9 && f[1] == 0x70 && fm_crc_a(f, 7) == (uint16_t)(f[7] | (f[8] << 8))) {
        r[0] = (f[0] == PICC_SEL_CL1 && chip.uid_len == 7) ? 0x04 : 0x08;
        with_crc(r, 1);
        push(r, 3);
        goto rx;
    }
    if (n == 4 && f[0] == PICC_HLTA) {
        chip.halted = true;
        chip.card_state = 0;
    }
timeout:
    chip.regs[FM_REG_COMIRQ] |= FM_IRQ_TIMER;
    return;
rx:
    chip.regs[FM_REG_COMIRQ] |= FM_IRQ_RX | FM_IRQ_IDLE;
}

static int sim_xfer(void *ctx, const uint8_t *tx, uint8_t *rx, size_t n)
{
    (void)ctx;
    if (n != 2) return -1;
    uint8_t reg = (tx[0] >> 1) & 0x3F;
    rx[0] = 0;
    if (tx[0] & 0x80) {
        if (reg == FM_REG_FIFODATA) rx[1] = chip.fifo_r < chip.fifo_n ? chip.fifo[chip.fifo_r++] : 0;
        else if (reg == FM_REG_FIFOLEVEL) rx[1] = (uint8_t)(chip.fifo_n - chip.fifo_r);
        else rx[1] = chip.regs[reg];
        return 0;
    }
    uint8_t v = tx[1];
    switch (reg) {
    case FM_REG_FIFODATA:
        if (chip.fifo_n < sizeof(chip.fifo)) chip.fifo[chip.fifo_n++] = v;
        break;
    case FM_REG_FIFOLEVEL:
        if (v & 0x80) chip.fifo_n = chip.fifo_r = 0;
        break;
    case FM_REG_COMIRQ:
        if (v & 0x80) chip.regs[reg] |= (uint8_t)(v & 0x7F);
        else chip.regs[reg] &= (uint8_t)~v;
        break;
    case FM_REG_COMMAND:
        if (v == FM_CMD_SOFTRESET) {
            memset(chip.regs, 0, sizeof(chip.regs));
            chip.regs[FM_REG_VERSION] = 0x88;
        } else {
            chip.regs[reg] = v;
        }
        break;
    case FM_REG_BITFRAMING:
        chip.regs[reg] = v;
        if ((v & 0x80) && chip.regs[FM_REG_COMMAND] == FM_CMD_TRANSCEIVE) {
            uint8_t frame[64];
            size_t fn = chip.fifo_n;
            memcpy(frame, chip.fifo, fn);
            card_rx(frame, fn, v & 7);
        }
        break;
    default:
        chip.regs[reg] = v;
        break;
    }
    return 0;
}

static const fm_bus_t bus = { .xfer = sim_xfer };

static void test_crc_a(void)
{
    /* ISO/IEC 14443-3 Annex B examples */
    CHECK_EQ(fm_crc_a((const uint8_t[]){ 0x00, 0x00 }, 2), 0x1EA0);
    CHECK_EQ(fm_crc_a((const uint8_t[]){ 0x12, 0x34 }, 2), 0xCF26);
}

static void test_reader(void)
{
    fm17550_t f;
    memset(&chip, 0, sizeof(chip));
    chip.regs[FM_REG_VERSION] = 0x88;
    CHECK_EQ(fm17550_init(&f, &bus), FM_OK);
    CHECK_EQ(f.version, 0x88);
    CHECK_EQ(chip.regs[FM_REG_TXCONTROL] & 3, 0); /* field off after init */

    uint8_t uid[FM_UID_MAX], len = 0, sak = 0;
    fm17550_field(&f, true);
    CHECK_EQ(fm17550_read_uid(&f, uid, &len, &sak), FM_NO_CARD);

    /* 4-byte UID card */
    chip.card = true;
    chip.uid_len = 4;
    memcpy(chip.uid, "\xDE\xAD\xBE\xEF", 4);
    CHECK_EQ(fm17550_read_uid(&f, uid, &len, &sak), FM_OK);
    CHECK_EQ(len, 4);
    CHECK(memcmp(uid, "\xDE\xAD\xBE\xEF", 4) == 0);
    CHECK_EQ(sak, 0x08);
    /* halted: lying on the reader it is not read again */
    CHECK_EQ(fm17550_read_uid(&f, uid, &len, &sak), FM_NO_CARD);
    /* taken away and presented again */
    chip.halted = false;
    CHECK_EQ(fm17550_read_uid(&f, uid, &len, &sak), FM_OK);

    /* 7-byte UID (cascade level 2) */
    chip.halted = false;
    chip.uid_len = 7;
    memcpy(chip.uid, "\x04\x11\x22\x33\x44\x55\x66", 7);
    CHECK_EQ(fm17550_read_uid(&f, uid, &len, &sak), FM_OK);
    CHECK_EQ(len, 7);
    CHECK(memcmp(uid, "\x04\x11\x22\x33\x44\x55\x66", 7) == 0);

    /* two cards at once */
    chip.halted = false;
    chip.second = true;
    CHECK_EQ(fm17550_read_uid(&f, uid, &len, &sak), FM_ERR_COLL);
    chip.second = false;

    /* field off: nothing answers */
    chip.halted = false;
    fm17550_field(&f, false);
    CHECK_EQ(fm17550_read_uid(&f, uid, &len, &sak), FM_NO_CARD);

    /* LPCD not configured for this board yet */
    CHECK_EQ(fm17550_lpcd_arm(&f, NULL), FM_ERR_CHIP);
    static const fm_reg_write_t w[] = { { 0x0F, 0x01 } };
    fm_lpcd_cfg_t cfg = { w, 1 };
    CHECK_EQ(fm17550_lpcd_arm(&f, &cfg), FM_OK);
}

/* Nothing on the bus: MISO floats high. */
static int dead_xfer(void *ctx, const uint8_t *tx, uint8_t *rx, size_t n)
{
    (void)ctx;
    (void)tx;
    memset(rx, 0xFF, n);
    return 0;
}

static void test_no_chip(void)
{
    fm17550_t f;
    fm_bus_t b = { .xfer = dead_xfer };
    CHECK_EQ(fm17550_init(&f, &b), FM_ERR_CHIP);
}

/* ---------------- keypad ---------------- */

/* channel n -> key: 0..9 on channels 0..9, '*' 10, '#' 11, bell 12 */
static const char MAP[KP_CHANNELS] = { '0', '1', '2', '3', '4', '5', '6', '7', '8', '9', '*', '#', 'B', 0, 0, 0 };

static unsigned tap(keypad_t *k, unsigned ch, uint32_t t)
{
    unsigned a = keypad_on_bitmap(k, (uint16_t)(1u << ch), t);
    a |= keypad_on_bitmap(k, 0, t + 50);
    return a;
}

static void test_keypad(void)
{
    keypad_t k;
    keypad_init(&k, MAP);
    unsigned a = tap(&k, 1, 1000);
    CHECK(a & KP_WAKE);
    CHECK(a & KP_DIGIT);
    CHECK(!(tap(&k, 2, 1100) & KP_WAKE));
    tap(&k, 3, 1200);
    CHECK(tap(&k, 11, 1300) & KP_SUBMIT);
    CHECK_EQ(k.submitted_len, 3);
    CHECK(memcmp(k.submitted, "123", 3) == 0);
    CHECK_EQ(k.len, 0);

    /* holding a key does not repeat it */
    keypad_on_bitmap(&k, 1u << 5, 2000);
    keypad_on_bitmap(&k, 1u << 5, 2050);
    keypad_on_bitmap(&k, 0, 2100);
    CHECK_EQ(k.len, 1);
    /* '*' clears */
    CHECK(tap(&k, 10, 2200) & KP_CLEAR);
    CHECK_EQ(k.len, 0);
    /* '#' with nothing typed submits nothing */
    CHECK(!(tap(&k, 11, 2300) & KP_SUBMIT));
    /* bell */
    CHECK(tap(&k, 12, 2400) & KP_BELL);
    /* full */
    for (unsigned i = 0; i < KP_MAX_DIGITS; i++) tap(&k, 7, 3000 + i * 100);
    CHECK(tap(&k, 7, 5000) & KP_FULL);
    CHECK_EQ(k.len, KP_MAX_DIGITS);
    /* idle timeout clears, next touch wakes again */
    CHECK_EQ(keypad_deadline(&k), 5000u + KP_IDLE_MS);
    CHECK_EQ(keypad_tick(&k, 5000 + KP_IDLE_MS - 1), KP_NONE);
    CHECK(keypad_tick(&k, 5000 + KP_IDLE_MS) & KP_TIMEOUT);
    CHECK_EQ(k.len, 0);
    CHECK_EQ(keypad_deadline(&k), 0u);
    CHECK(tap(&k, 1, 20000) & KP_WAKE);
}

int main(void)
{
    printf("driver tests\n");
    RUN(test_crc_a);
    RUN(test_reader);
    RUN(test_no_chip);
    RUN(test_keypad);
    UNIT_DONE();
}
