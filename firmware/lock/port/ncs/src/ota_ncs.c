/*
 * Update slot for the portable OTA session (app/lock_ota.c) on MCUboot:
 * the image goes into slot1 as it arrives, MCUboot is asked for a test
 * swap, the new firmware confirms itself once its self-test passes and the
 * gateway accepted it; otherwise MCUboot swaps the old one back at the next
 * restart. docs/ble/lock-protocol.md 18, docs/ble/nrf54l15-dk-lock-bench.md.
 *
 * RRAM: no erase before write, but writes go in 16-byte lines. A partial
 * line at a persist point is written padded and written again when it
 * fills (RRAM can be rewritten in place).
 */
#include "ota_ncs.h"

#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/reboot.h>

#include "console.h"

#if defined(CONFIG_BOOTLOADER_MCUBOOT) && PARTITION_EXISTS(slot1_partition)
#include <zephyr/dfu/mcuboot.h>

#define SLOT_ID   PARTITION_ID(slot1_partition)
#define LINE      16u
#define TRAILER   0x4000u /* kept free for MCUboot's swap status and trailer */

static const struct flash_area *fa;
static uint32_t pos;       /* next byte in the slot */
static uint8_t line[LINE]; /* the line pos is in */

static int area(void)
{
    if (!fa && flash_area_open(SLOT_ID, &fa) != 0) {
        fa = NULL;
        return -1;
    }
    return 0;
}

static uint32_t o_slot_size(void *ctx)
{
    ARG_UNUSED(ctx);
    return area() == 0 && fa->fa_size > TRAILER ? (uint32_t)fa->fa_size - TRAILER : 0;
}

static int o_open(void *ctx, uint32_t offset)
{
    ARG_UNUSED(ctx);
    if (area() != 0 || offset % LINE) return -1;
    if (offset == 0) {
        /* a new image: nothing of an old one (trailer) may remain */
        LOG("OTA: clearing the update slot (%u KB)", (unsigned)(fa->fa_size / 1024));
        if (flash_area_flatten(fa, 0, fa->fa_size) != 0) return -1;
    }
    pos = offset;
    memset(line, 0xFF, sizeof(line));
    return 0;
}

static int o_write(void *ctx, const uint8_t *d, size_t n)
{
    ARG_UNUSED(ctx);
    while (n) {
        uint32_t in = pos % LINE, k = LINE - in;
        if (k > n) k = (uint32_t)n;
        memcpy(line + in, d, k);
        pos += k;
        d += k;
        n -= k;
        if (pos % LINE == 0) {
            if (flash_area_write(fa, pos - LINE, line, LINE) != 0) return -1;
            memset(line, 0xFF, sizeof(line));
        }
    }
    return 0;
}

static int o_flush(void *ctx)
{
    ARG_UNUSED(ctx);
    if (pos % LINE == 0) return 0;
    return flash_area_write(fa, pos - pos % LINE, line, LINE) == 0 ? 0 : -1;
}

static int o_read(void *ctx, uint32_t off, uint8_t *b, size_t n)
{
    ARG_UNUSED(ctx);
    return area() == 0 && flash_area_read(fa, off, b, n) == 0 ? 0 : -1;
}

/* MCUboot header in the slot: magic, and the version the platform said. */
static int o_check(void *ctx, uint32_t size, const uint8_t ver[4])
{
    ARG_UNUSED(ctx);
    struct mcuboot_img_header h;
    if (boot_read_bank_header(SLOT_ID, &h, sizeof(h)) != 0 || h.mcuboot_version != 1) {
        LOG("OTA: no MCUboot image header in the slot");
        return LOCK_OTA_R_SIGNATURE;
    }
    const struct mcuboot_img_sem_ver *v = &h.h.v1.sem_ver;
    if (v->major != ver[0] || v->minor != ver[1] || (uint8_t)v->revision != ver[2] ||
        (uint8_t)v->build_num != ver[3]) {
        LOG("OTA: image is %u.%u.%u+%u, not the announced version", v->major, v->minor, v->revision,
            (unsigned)v->build_num);
        return LOCK_OTA_R_SIGNATURE;
    }
    if (h.h.v1.image_size > size) return LOCK_OTA_R_SIZE;
    return 0; /* MCUboot checks the signature itself at the swap */
}

static void o_apply(void *ctx)
{
    ARG_UNUSED(ctx);
    int err = boot_request_upgrade(BOOT_UPGRADE_TEST);
    LOG("OTA: restarting into the new image (test swap%s)", err ? ", request FAILED" : "");
    k_msleep(100);
    sys_reboot(SYS_REBOOT_WARM);
}

static void o_confirm(void *ctx)
{
    ARG_UNUSED(ctx);
    int err = boot_write_img_confirmed();
    LOG("OTA: new image confirmed%s", err ? " (FAILED)" : "");
}

static int o_selftest(void *ctx)
{
    ARG_UNUSED(ctx);
#if defined(CONFIG_SL_OTA_SELFTEST_FAIL)
    LOG("OTA: self-test fails on purpose (CONFIG_SL_OTA_SELFTEST_FAIL)");
    return -1;
#else
    return 0; /* storage, keys and radio were checked by reaching READY */
#endif
}

static void o_reboot(void *ctx)
{
    ARG_UNUSED(ctx);
    LOG("OTA: self-test failed, restarting unconfirmed (MCUboot reverts)");
    k_msleep(100);
    sys_reboot(SYS_REBOOT_WARM);
}

static const lock_ota_ops_t ops = {
    .slot_size = o_slot_size, .open = o_open, .write = o_write, .flush = o_flush, .read = o_read,
    .check = o_check, .apply = o_apply, .confirm = o_confirm, .selftest = o_selftest, .reboot = o_reboot,
};

const lock_ota_ops_t *ota_ncs_ops(void) { return area() == 0 ? &ops : NULL; }
bool ota_ncs_trial(void) { return !boot_is_img_confirmed(); }
void ota_ncs_confirm_now(void) { (void)boot_write_img_confirmed(); }

#else

const lock_ota_ops_t *ota_ncs_ops(void) { return NULL; }
bool ota_ncs_trial(void) { return false; }
void ota_ncs_confirm_now(void) {}

#endif
