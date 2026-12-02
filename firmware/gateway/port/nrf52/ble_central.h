/*
 * BLE central for the gateway on nRF52832 + S132: scanning, one connection
 * per lock (up to GW_MAX_CONNS), discovery of the SLB service, notifications,
 * writes. Feeds the engine (core/gw.c) and carries out its radio operations.
 */
#ifndef BLE_CENTRAL_H
#define BLE_CENTRAL_H

#include <stdint.h>

#include "gw_app.h"

/* addr: BLE identity to use (6 bytes LSB first, public), NULL = the chip's
 * own random static address. Locks whitelist this address (CFG_BLE_GW). */
void ble_central_init(gw_app_t *app, const uint8_t *addr);
/* Current address, LSB first. */
void ble_central_addr(uint8_t out[6], uint8_t *type);
/* Radio operations for gw_ops_t. */
int ble_central_connect(void *ctx, uint8_t idx, uint64_t eui, const uint8_t addr[7]);
int ble_central_disconnect(void *ctx, uint8_t idx, uint64_t eui);
int ble_central_write(void *ctx, uint8_t idx, uint64_t eui, const uint8_t *frame, size_t n);
/* Links up (discovered + subscribed). */
uint8_t ble_central_links(void);

#endif
