/*
 * Flash storage (FDS): provisioning, the last lock list from the platform
 * (down/gw JSON) and the link frame-counter reservation.
 */
#ifndef STORAGE_H
#define STORAGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "eth_w5500.h"
#include "gw.h"

#define PROV_MAGIC   0x53475731u /* "SGW1" */
/* down/gw for GW_MAX_LOCKS locks (~128 B each): 3 KB for 24 (nRF52832),
 * 3.75 KB for 30 (nRF52840); one FDS record, below the 4 KB virtual page. */
#define CONFIG_MAX   (128u * GW_MAX_LOCKS)

typedef struct {
    uint32_t  magic;
    char      id[32];      /* gw-<building>-<n>, as registered on the platform */
    char      tenant[32];
    uint64_t  eui;         /* gateway EUI (wrapped keys are bound to it) */
    uint8_t   k_wrap[16];  /* key-wrapping key from the platform */
    eth_cfg_t net;
    char      mqtt_user[32];
    char      mqtt_pass[48];
    uint8_t   max_conns;
    uint8_t   ble_addr_set; /* 1: use ble_addr (demo platform), 0: the chip's own address */
    uint8_t   ble_addr[6];  /* LSB first, public address */
    uint8_t   pad[0x2];
} prov_t;

void storage_init(void);
bool storage_prov_load(prov_t *p);
bool storage_prov_save(const prov_t *p);
void storage_prov_erase(void);
/* The saved down/gw JSON, in flash (valid until the next write), or NULL. */
const char *storage_config(size_t *n);
bool storage_config_save(const char *json, size_t n);
void storage_config_erase(void);
/* Frame counters: returns the first counter to use after boot and reserves
 * a block; storage_fc_check() reserves the next block before it runs out. */
uint32_t storage_fc_boot(void);
void storage_fc_check(uint32_t fc);
/* true while a flash write is in progress */
bool storage_busy(void);
void storage_report(void); /* FDS statistics on the console */

#endif
