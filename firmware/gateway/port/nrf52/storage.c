/* FDS records, see storage.h. Writes are asynchronous (SoftDevice flash
 * access between radio events); the data buffers stay static until done. */
#include "storage.h"

#include <string.h>

#include "app_error.h"
#include "fds.h"
#include "console.h"
#include "nrf_sdh.h"

#define FILE_GW     0x5347u
#define KEY_PROV    0x0001u
#define KEY_CONFIG  0x0002u
#define KEY_FC      0x0003u
#define FC_BLOCK    65536u
#define FC_MARGIN   8192u

static volatile bool inited;
static volatile int  writes; /* in flight */
static uint32_t      fc_reserved;

static union {
    prov_t   p;
    uint32_t w[(sizeof(prov_t) + 3) / 4];
} prov_buf;
static uint32_t cfg_buf[(CONFIG_MAX + 4 + 3) / 4]; /* length word + JSON */
static uint32_t fc_buf;

static void fds_evt(fds_evt_t const *e)
{
    switch (e->id) {
    case FDS_EVT_INIT:
        if (e->result != NRF_SUCCESS) LOG("flash: FDS init failed: %lu", (unsigned long)e->result);
        inited = e->result == NRF_SUCCESS;
        break;
    case FDS_EVT_WRITE:
    case FDS_EVT_UPDATE:
    case FDS_EVT_DEL_RECORD:
    case FDS_EVT_DEL_FILE:
        if (writes > 0) writes--;
        if (e->result != NRF_SUCCESS) LOG("flash write failed: %lu", (unsigned long)e->result);
        break;
    case FDS_EVT_GC:
        break;
    default:
        break;
    }
}

bool storage_busy(void) { return writes > 0; }

extern uint32_t gw_millis(void);

/* SoC events complete the flash operation. Give up after 5 s so a stuck
 * write shows up on the console instead of hanging the gateway. */
static void wait_idle(void)
{
    uint32_t t = gw_millis();
    while (writes > 0) {
        nrf_sdh_evts_poll();
        if (gw_millis() - t > 5000) {
            LOG("flash: no completion event after 5 s (%d pending)", writes);
            writes = 0;
            return;
        }
    }
}

void storage_init(void)
{
    APP_ERROR_CHECK(fds_register(fds_evt));
    APP_ERROR_CHECK(fds_init());
    while (!inited) nrf_sdh_evts_poll();
    fds_stat_t st;
    if (fds_stat(&st) == NRF_SUCCESS && st.dirty_records > 8) (void)fds_gc();
    storage_report();
}

void storage_report(void)
{
    fds_stat_t st;
    ret_code_t err = fds_stat(&st);
    if (err != NRF_SUCCESS) {
        LOG("flash: fds_stat failed: %lu", (unsigned long)err);
        return;
    }
    fds_record_desc_t d;
    fds_find_token_t tok;
    memset(&tok, 0, sizeof(tok));
    bool prov = fds_record_find(FILE_GW, KEY_PROV, &d, &tok) == NRF_SUCCESS;
    LOG("flash: %u pages, %u valid / %u dirty records, %u words used%s, provisioning record %s",
        (unsigned)st.pages_available, (unsigned)st.valid_records, (unsigned)st.dirty_records,
        (unsigned)st.words_used, st.corruption ? ", CORRUPTION" : "", prov ? "present" : "absent");
}

static bool find(uint16_t key, fds_record_desc_t *d)
{
    fds_find_token_t tok;
    memset(&tok, 0, sizeof(tok));
    return fds_record_find(FILE_GW, key, d, &tok) == NRF_SUCCESS;
}

static bool put(uint16_t key, const void *data, size_t words)
{
    fds_record_t r = {.file_id = FILE_GW, .key = key, .data = {.p_data = data, .length_words = (uint32_t)words}};
    fds_record_desc_t d;
    ret_code_t err;
    for (int attempt = 0; attempt < 2; attempt++) {
        err = find(key, &d) ? fds_record_update(&d, &r) : fds_record_write(NULL, &r);
        if (err == NRF_SUCCESS) {
            writes++;
            return true;
        }
        if (err != FDS_ERR_NO_SPACE_IN_FLASH) break;
        writes++; /* garbage collection completes with an event too */
        if (fds_gc() != NRF_SUCCESS) writes--;
        wait_idle();
    }
    LOG("flash: cannot store record %u (%lu)", (unsigned)key, (unsigned long)err);
    return false;
}

static const void *get(uint16_t key, size_t *bytes)
{
    fds_record_desc_t d;
    fds_flash_record_t fr;
    if (!find(key, &d) || fds_record_open(&d, &fr) != NRF_SUCCESS) return NULL;
    *bytes = fr.p_header->length_words * 4u;
    const void *p = fr.p_data;
    (void)fds_record_close(&d); /* data stays readable until the record is rewritten */
    return p;
}

bool storage_prov_load(prov_t *p)
{
    size_t n = 0;
    const prov_t *f = get(KEY_PROV, &n);
    if (!f || n < sizeof(prov_t) || f->magic != PROV_MAGIC) return false;
    memcpy(p, f, sizeof(*p));
    return true;
}

bool storage_prov_save(const prov_t *p)
{
    wait_idle();
    prov_buf.p = *p;
    prov_buf.p.magic = PROV_MAGIC;
    bool ok = put(KEY_PROV, prov_buf.w, sizeof(prov_buf.w) / 4);
    wait_idle();
    if (ok) { /* read it back: what the next boot will see */
        static prov_t back;
        ok = storage_prov_load(&back) && !memcmp(&back, &prov_buf.p, sizeof(back));
        if (!ok) LOG("flash: provisioning record does not read back");
    }
    return ok;
}

static void del(uint16_t key)
{
    fds_record_desc_t d;
    if (find(key, &d) && fds_record_delete(&d) == NRF_SUCCESS) writes++;
    wait_idle();
}

void storage_prov_erase(void) { del(KEY_PROV); }
void storage_config_erase(void) { del(KEY_CONFIG); }

const char *storage_config(size_t *n)
{
    size_t bytes = 0;
    const uint32_t *w = get(KEY_CONFIG, &bytes);
    if (!w || bytes < 4 || w[0] > bytes - 4) return NULL;
    *n = w[0];
    return (const char *)(w + 1);
}

bool storage_config_save(const char *json, size_t n)
{
    if (n > CONFIG_MAX) return false;
    if (writes > 0) return false; /* the next down/gw version comes again (retained) */
    memset(cfg_buf, 0, sizeof(cfg_buf));
    cfg_buf[0] = (uint32_t)n;
    memcpy(cfg_buf + 1, json, n);
    return put(KEY_CONFIG, cfg_buf, 1 + (n + 3) / 4);
}

uint32_t storage_fc_boot(void)
{
    size_t n = 0;
    const uint32_t *f = get(KEY_FC, &n);
    uint32_t start = (f && n >= 4) ? *f : 0;
    fc_reserved = start;
    storage_fc_check(start);
    wait_idle();
    return start; /* every counter below the stored bound may have been used */
}

void storage_fc_check(uint32_t fc)
{
    if (fc + FC_MARGIN < fc_reserved || writes > 0) return;
    fc_buf = fc_reserved + FC_BLOCK;
    if (put(KEY_FC, &fc_buf, 1)) fc_reserved = fc_buf;
}
