/*
 * BLE peripheral for the DK lock prototype on S140 (nRF52840) / S132
 * (nRF52832): the SLB GATT service, one advertising set with the filter
 * accept list, two peripheral links (gateway + phone), and ble_node_ops_t.
 *
 * SoftDevice events are only queued by the observer; ble_periph_process()
 * hands them to the lock node from the main loop, so the node never runs
 * inside a flash wait (hal_nvm_write polls the SoftDevice).
 */
#ifndef BLE_PERIPH_H
#define BLE_PERIPH_H

#include <stdbool.h>
#include <stdint.h>

#include "lock_main_ble.h"

void ble_periph_init(lock_main_t *lm);
extern const ble_node_ops_t ble_periph_ops;
/* Queued SoftDevice events -> lock node. Returns true if any was handled. */
bool ble_periph_process(uint32_t now);
uint32_t ble_periph_random(void);
/* This chip's BLE address (LSB first) and whether it is public. */
void ble_periph_addr(uint8_t out[6], bool *is_public);
bool ble_periph_gateway_connected(void);
bool ble_periph_phone_connected(void);

#endif
