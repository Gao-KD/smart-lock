/*
 * SoftDevice event interrupt for the polled dispatch model
 * (NRF_SDH_DISPATCH_MODEL 2, gateway and DK lock).
 *
 * nrf_sdh_enable_request() enables SD_EVT_IRQn whatever the dispatch model,
 * but nrf_sdh.c defines SD_EVT_IRQHandler only for the interrupt and
 * app_scheduler models. With polling, the first SoftDevice event (the first
 * flash write completing, the first BLE event) used to land in the startup
 * file's Default_Handler, an endless loop above the UART's priority: the
 * console stopped mid-line and the watchdog reset the board after 8 s,
 * leaving a half-written FDS record. The events stay queued in the
 * SoftDevice; the main loop collects them with nrf_sdh_evts_poll().
 */
#include "nrf.h"
#include "nrf_sdm.h"

void SD_EVT_IRQHandler(void)
{
}
