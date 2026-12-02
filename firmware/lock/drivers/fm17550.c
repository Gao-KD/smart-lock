/* FM17550 reader driver, see fm17550.h. */
#include "fm17550.h"

#include <string.h>

/* SPI address byte: bit 7 = read, bits 6..1 = register, bit 0 = 0. */
#define ADDR_W(r) ((uint8_t)(((r) << 1) & 0x7E))
#define ADDR_R(r) ((uint8_t)(ADDR_W(r) | 0x80))

int fm17550_write(fm17550_t *f, uint8_t reg, uint8_t v)
{
    uint8_t tx[2] = { ADDR_W(reg), v }, rx[2];
    return f->bus.xfer(f->bus.ctx, tx, rx, 2);
}

int fm17550_read(fm17550_t *f, uint8_t reg, uint8_t *v)
{
    uint8_t tx[2] = { ADDR_R(reg), 0 }, rx[2] = { 0, 0 };
    int rc = f->bus.xfer(f->bus.ctx, tx, rx, 2);
    *v = rx[1];
    return rc;
}

static int set_bits(fm17550_t *f, uint8_t reg, uint8_t mask, bool on)
{
    uint8_t v;
    if (fm17550_read(f, reg, &v)) return -1;
    return fm17550_write(f, reg, on ? (uint8_t)(v | mask) : (uint8_t)(v & ~mask));
}

uint16_t fm_crc_a(const uint8_t *d, size_t n)
{
    uint16_t crc = 0x6363;
    for (size_t i = 0; i < n; i++) {
        uint8_t b = (uint8_t)(d[i] ^ (uint8_t)crc);
        b = (uint8_t)(b ^ (b << 4));
        crc = (uint16_t)((crc >> 8) ^ ((uint16_t)b << 8) ^ ((uint16_t)b << 3) ^ (b >> 4));
    }
    return crc;
}

fm_status_t fm17550_init(fm17550_t *f, const fm_bus_t *bus)
{
    memset(f, 0, sizeof(*f));
    f->bus = *bus;
    if (fm17550_write(f, FM_REG_COMMAND, FM_CMD_SOFTRESET)) return FM_ERR_BUS;
    if (f->bus.delay_us) f->bus.delay_us(f->bus.ctx, 2000);
    if (fm17550_read(f, FM_REG_VERSION, &f->version)) return FM_ERR_BUS;
    if (f->version == 0x00 || f->version == 0xFF) return FM_ERR_CHIP; /* nothing on the bus */
    /* Timer: auto start after send, 13.56 MHz / (2*0xA9+1) ~ 40 kHz, 25 ms (1000 ticks): answer timeout. */
    fm17550_write(f, FM_REG_TMODE, 0x80);
    fm17550_write(f, FM_REG_TPRESCALER, 0xA9);
    fm17550_write(f, FM_REG_TRELOAD_H, 0x03);
    fm17550_write(f, FM_REG_TRELOAD_L, 0xE8);
    fm17550_write(f, FM_REG_TXASK, 0x40);  /* 100 % ASK */
    fm17550_write(f, FM_REG_MODE, 0x3D);   /* CRC preset 0x6363 (ISO 14443A) */
    fm17550_write(f, FM_REG_TXMODE, 0x00); /* 106 kbit/s, CRC done in software */
    fm17550_write(f, FM_REG_RXMODE, 0x00);
    fm17550_field(f, false);
    return FM_OK;
}

void fm17550_field(fm17550_t *f, bool on) { (void)set_bits(f, FM_REG_TXCONTROL, 0x03, on); }

/* One frame out, one frame back. tx_last_bits: valid bits of the last byte
 * (0 = 8). Returns the received byte count (>= 0) or an fm_status_t. */
static int transceive(fm17550_t *f, const uint8_t *tx, size_t n, uint8_t tx_last_bits, uint8_t *rx, size_t cap)
{
    uint8_t v;
    fm17550_write(f, FM_REG_COMMAND, FM_CMD_IDLE);
    fm17550_write(f, FM_REG_COMIRQ, 0x7F);    /* clear all */
    fm17550_write(f, FM_REG_FIFOLEVEL, 0x80); /* flush */
    for (size_t i = 0; i < n; i++) fm17550_write(f, FM_REG_FIFODATA, tx[i]);
    fm17550_write(f, FM_REG_BITFRAMING, (uint8_t)(tx_last_bits & 7u));
    fm17550_write(f, FM_REG_COMMAND, FM_CMD_TRANSCEIVE);
    set_bits(f, FM_REG_BITFRAMING, 0x80, true); /* StartSend */
    uint8_t irq = 0;
    for (int spin = 0; spin < 200; spin++) { /* the 25 ms chip timer ends it first */
        if (fm17550_read(f, FM_REG_COMIRQ, &irq)) return FM_ERR_BUS;
        if (irq & (FM_IRQ_RX | FM_IRQ_IDLE | FM_IRQ_TIMER)) break;
        if (f->bus.delay_us) f->bus.delay_us(f->bus.ctx, 200);
    }
    set_bits(f, FM_REG_BITFRAMING, 0x80, false);
    if (!(irq & (FM_IRQ_RX | FM_IRQ_IDLE))) return FM_NO_CARD;
    fm17550_read(f, FM_REG_ERROR, &v);
    if (v & 0x08) return FM_ERR_COLL; /* CollErr */
    if (v & 0x13) return FM_ERR_PROTO; /* BufferOvfl, ParityErr, ProtocolErr */
    uint8_t level;
    fm17550_read(f, FM_REG_FIFOLEVEL, &level);
    if (level == 0 && (irq & FM_IRQ_TIMER)) return FM_NO_CARD;
    if (level > cap) return FM_ERR_PROTO;
    for (uint8_t i = 0; i < level; i++) fm17550_read(f, FM_REG_FIFODATA, &rx[i]);
    return level;
}

/* Anticollision + select at one cascade level: 5 bytes (4 UID/CT + BCC). */
static fm_status_t cascade(fm17550_t *f, uint8_t sel, uint8_t out4[4], uint8_t *sak)
{
    uint8_t cmd[9] = { sel, 0x20 }, r[5];
    fm17550_write(f, FM_REG_COLL, 0x80); /* ValuesAfterColl = 0: bits after a collision are cleared */
    int n = transceive(f, cmd, 2, 0, r, sizeof(r));
    if (n < 0) return (fm_status_t)n;
    if (n != 5 || (uint8_t)(r[0] ^ r[1] ^ r[2] ^ r[3]) != r[4]) return FM_ERR_PROTO;
    cmd[1] = 0x70;
    memcpy(cmd + 2, r, 5);
    uint16_t crc = fm_crc_a(cmd, 7);
    cmd[7] = (uint8_t)crc;
    cmd[8] = (uint8_t)(crc >> 8);
    uint8_t s[3];
    n = transceive(f, cmd, 9, 0, s, sizeof(s));
    if (n < 0) return (fm_status_t)n;
    if (n != 3 || fm_crc_a(s, 1) != (uint16_t)(s[1] | (s[2] << 8))) return FM_ERR_PROTO;
    memcpy(out4, r, 4);
    *sak = s[0];
    return FM_OK;
}

fm_status_t fm17550_read_uid(fm17550_t *f, uint8_t uid[FM_UID_MAX], uint8_t *uid_len, uint8_t *sak)
{
    f->reads++;
    /* REQA, not WUPA: a card we already read and halted stays quiet while
     * it lies on the reader, so it is not counted again every poll. */
    uint8_t reqa = PICC_REQA, atqa[2];
    int n = transceive(f, &reqa, 1, 7, atqa, sizeof(atqa));
    if (n < 0 || n != 2) {
        if (n == FM_NO_CARD) f->no_card++;
        else f->errors++;
        return n < 0 ? (fm_status_t)n : FM_ERR_PROTO;
    }
    uint8_t cl[4], s = 0;
    fm_status_t st = cascade(f, PICC_SEL_CL1, cl, &s);
    if (st != FM_OK) {
        f->errors++;
        return st;
    }
    if (!(s & 0x04)) { /* UID complete: single size */
        memcpy(uid, cl, 4);
        *uid_len = 4;
    } else {
        if (cl[0] != PICC_CT) {
            f->errors++;
            return FM_ERR_PROTO;
        }
        uint8_t c2[4];
        st = cascade(f, PICC_SEL_CL2, c2, &s);
        if (st != FM_OK) {
            f->errors++;
            return st;
        }
        if (s & 0x04) {
            f->errors++;
            return FM_ERR_PROTO; /* triple size UIDs are not used for campus cards */
        }
        memcpy(uid, cl + 1, 3);
        memcpy(uid + 3, c2, 4);
        *uid_len = 7;
    }
    *sak = s;
    /* HLTA: the card stays quiet until it is taken away; no answer expected. */
    uint8_t hlta[4] = { PICC_HLTA, 0x00 };
    uint16_t crc = fm_crc_a(hlta, 2);
    hlta[2] = (uint8_t)crc;
    hlta[3] = (uint8_t)(crc >> 8);
    uint8_t dummy[2];
    (void)transceive(f, hlta, 4, 0, dummy, sizeof(dummy));
    return FM_OK;
}

fm_status_t fm17550_lpcd_arm(fm17550_t *f, const fm_lpcd_cfg_t *cfg)
{
    if (!cfg || cfg->n == 0) return FM_ERR_CHIP;
    fm17550_field(f, false);
    for (size_t i = 0; i < cfg->n; i++) {
        if (fm17550_write(f, cfg->writes[i].reg, cfg->writes[i].value)) return FM_ERR_BUS;
    }
    return FM_OK;
}
