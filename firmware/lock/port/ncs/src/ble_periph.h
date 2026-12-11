/*
 * Zephyr Bluetooth peripheral for the nRF54L15 lock: the SLB GATT service,
 * connectable advertising with the filter accept list, two peripheral
 * links (gateway + phone), and ble_node_ops_t. Same contract as
 * port/nrf52/ble_periph.h.
 *
 * Stack callbacks (Bluetooth RX thread) only queue events and wake the main
 * loop; ble_periph_process() hands them to the lock node from the main
 * thread, so the lock logic always runs in one thread.
 */
#ifndef BLE_PERIPH_H
#define BLE_PERIPH_H

#include <stdbool.h>
#include <stdint.h>

#include "lock_main_ble.h"

/* wake: called from stack callbacks when an event is queued. 0 or -errno. */
int ble_periph_init(lock_main_t *lm, void (*wake)(void));
extern const ble_node_ops_t ble_periph_ops;
/* Queued stack events -> lock node. Returns true if any was handled. */
bool ble_periph_process(uint32_t now);
uint32_t ble_periph_random(void);
/* This chip's BLE address (LSB first) and whether it is public. */
void ble_periph_addr(uint8_t out[6], bool *is_public);
bool ble_periph_gateway_connected(void);
bool ble_periph_phone_connected(void);

#endif
