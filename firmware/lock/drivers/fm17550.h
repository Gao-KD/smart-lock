/*
 * FM17550 (Fudan Micro) 13.56 MHz reader driver: reads the UID of an
 * ISO/IEC 14443 Type A card (campus cards are matched by UID only, see
 * docs/lock-features.md). The FM17550 register set and command set are
 * MFRC522-compatible; that is the subset used here. Portable C: the SPI
 * bus comes in through fm_bus_t (EFR32: port/efr32/periph_efr32.c; host
 * tests: a simulated chip and card).
 *
 * Power: the lock keeps the reader in low-power card detection (LPCD) and
 * wakes on NFC_IRQ (board.h PA4). LPCD is configured through FM17550
 * extension registers that the MFRC522 does not have; fm17550_lpcd_arm()
 * takes those register writes from the board (fm_lpcd_cfg_t) so the values
 * found at bring-up (detection threshold, period, which depend on the coil
 * and the panel) live in one table, not in the driver.
 */
#ifndef FM17550_H
#define FM17550_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    /* Full-duplex transfer of n bytes with chip select asserted. */
    int (*xfer)(void *ctx, const uint8_t *tx, uint8_t *rx, size_t n);
    void (*delay_us)(void *ctx, uint32_t us);
    void *ctx;
} fm_bus_t;

/* MFRC522-compatible registers used by the driver. */
enum {
    FM_REG_COMMAND = 0x01, FM_REG_COMIEN = 0x02, FM_REG_COMIRQ = 0x04, FM_REG_DIVIRQ = 0x05,
    FM_REG_ERROR = 0x06, FM_REG_STATUS2 = 0x08, FM_REG_FIFODATA = 0x09, FM_REG_FIFOLEVEL = 0x0A,
    FM_REG_CONTROL = 0x0C, FM_REG_BITFRAMING = 0x0D, FM_REG_COLL = 0x0E, FM_REG_MODE = 0x11,
    FM_REG_TXMODE = 0x12, FM_REG_RXMODE = 0x13, FM_REG_TXCONTROL = 0x14, FM_REG_TXASK = 0x15,
    FM_REG_TMODE = 0x2A, FM_REG_TPRESCALER = 0x2B, FM_REG_TRELOAD_H = 0x2C, FM_REG_TRELOAD_L = 0x2D,
    FM_REG_VERSION = 0x37
};
enum { FM_CMD_IDLE = 0x00, FM_CMD_TRANSCEIVE = 0x0C, FM_CMD_SOFTRESET = 0x0F };
/* ComIrqReg bits */
#define FM_IRQ_TIMER 0x01u
#define FM_IRQ_ERR   0x02u
#define FM_IRQ_IDLE  0x10u
#define FM_IRQ_RX    0x20u

/* ISO 14443-3 */
#define PICC_REQA    0x26u
#define PICC_WUPA    0x52u
#define PICC_SEL_CL1 0x93u
#define PICC_SEL_CL2 0x95u
#define PICC_HLTA    0x50u
#define PICC_CT      0x88u /* cascade tag */

#define FM_UID_MAX 10u

typedef enum {
    FM_OK = 0,
    FM_NO_CARD = -1,   /* nothing answered (timeout) */
    FM_ERR_BUS = -2,
    FM_ERR_PROTO = -3, /* CRC/BCC/parity error, garbled answer */
    FM_ERR_COLL = -4,  /* two cards in the field */
    FM_ERR_CHIP = -5   /* reader not found / unexpected version */
} fm_status_t;

typedef struct {
    uint8_t reg, value;
} fm_reg_write_t;

/* LPCD register writes for this board (FM17550 datasheet, LPCD chapter),
 * filled in at bring-up. n = 0: LPCD not configured, the driver reports
 * FM_ERR_CHIP from fm17550_lpcd_arm and the port polls instead. */
typedef struct {
    const fm_reg_write_t *writes;
    size_t n;
} fm_lpcd_cfg_t;

typedef struct {
    fm_bus_t bus;
    uint8_t  version;
    uint32_t reads, no_card, errors;
} fm17550_t;

/* Soft reset, check the version register, ISO 14443A settings, field off. */
fm_status_t fm17550_init(fm17550_t *f, const fm_bus_t *bus);
/* RF field on/off (TxControl TX1/TX2). Field on costs ~60-100 mA. */
void fm17550_field(fm17550_t *f, bool on);
/* With the field on: wake a card (REQA), anticollision + select through
 * cascade levels 1-2. uid is 4 or 7 bytes. The card is halted afterwards
 * so it does not answer again until it leaves the field. */
fm_status_t fm17550_read_uid(fm17550_t *f, uint8_t uid[FM_UID_MAX], uint8_t *uid_len, uint8_t *sak);
/* Writes the board's LPCD registers and enters card detection. */
fm_status_t fm17550_lpcd_arm(fm17550_t *f, const fm_lpcd_cfg_t *cfg);

/* Register access (exposed for the bring-up program). */
int fm17550_write(fm17550_t *f, uint8_t reg, uint8_t v);
int fm17550_read(fm17550_t *f, uint8_t reg, uint8_t *v);

/* ISO 14443-3 CRC_A. */
uint16_t fm_crc_a(const uint8_t *d, size_t n);

#ifdef __cplusplus
}
#endif

#endif /* FM17550_H */
