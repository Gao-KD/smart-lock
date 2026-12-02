/*
 * Gateway bench board: nRF52832 DK (PCA10040) + a W5500 Ethernet module on
 * SPI. Wiring and power: docs/gateway/nrf52-w5500.md.
 *
 *   W5500    nRF52 DK            (Arduino header name)
 *   SCLK  -> P0.25                D13
 *   MOSI  -> P0.23                D11
 *   MISO  -> P0.24                D12
 *   SCSn  -> P0.22                D10
 *   RSTn  -> P0.12                D1
 *   INTn  -> P0.11                D0   (not used: the firmware polls)
 *   3V3   -> VDD (bench) or a separate 3.3 V supply, GND common
 *
 * LEDs (active low): LED1 P0.17 Ethernet link + broker connected,
 * LED2 P0.18 clock known (SNTP), LED3 P0.19 at least one lock ready,
 * LED4 P0.20 provisioning missing. Console: UART P0.06 TX / P0.08 RX
 * (the DK's J-Link virtual COM port), 115200 8N1.
 */
#ifndef BOARD_NRF52_H
#define BOARD_NRF52_H

#define PIN_ETH_SCK   25
#define PIN_ETH_MOSI  23
#define PIN_ETH_MISO  24
#define PIN_ETH_CS    22
#define PIN_ETH_RST   12
#define PIN_ETH_INT   11

#define PIN_LED_NET   17
#define PIN_LED_CLOCK 18
#define PIN_LED_LOCKS 19
#define PIN_LED_SETUP 20

#define PIN_UART_TX   6
#define PIN_UART_RX   8

/* W5500 sockets */
#define SOCK_MQTT 0
#define SOCK_SNTP 1
#define SOCK_DHCP 2

#endif
