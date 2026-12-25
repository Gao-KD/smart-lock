/*
 * Gateway bench boards: Nordic DK + a W5500 Ethernet module on SPI.
 * Wiring and power: docs/gateway/nrf52840-dk.md (nRF52840 DK) and
 * docs/gateway/nrf52-w5500.md (nRF52832 DK). Pick the board with
 * `make BOARD=pca10056` (default) or `make BOARD=pca10040`.
 *
 * The W5500 goes on the same Arduino header positions on both DKs, so the
 * jumper wires are the same; only the nRF pin numbers differ.
 *
 *   W5500   Arduino   PCA10056 (nRF52840 DK)   PCA10040 (nRF52 DK)
 *   SCLK -> D13       P1.15                    P0.25
 *   MOSI -> D11       P1.13                    P0.23
 *   MISO -> D12       P1.14                    P0.24
 *   SCSn -> D10       P1.12                    P0.22
 *   RSTn -> D1        P1.02                    P0.12
 *   INTn -> D0        P1.01                    P0.11   (not used: the firmware polls)
 *   3V3  -> VDD (bench) or a separate 3.3 V supply, GND common
 *
 * LEDs (active low), same meaning on both boards: LED1 Ethernet link +
 * broker connected, LED2 clock known (SNTP), LED3 at least one lock ready,
 * LED4 provisioning missing. Console: UART P0.06 TX / P0.08 RX on both DKs
 * (the J-Link virtual COM port), 115200 8N1.
 */
#ifndef BOARD_NRF52_H
#define BOARD_NRF52_H

/* nRF5 SDK pin numbering: port 1 pin n is 32 + n (NRF_GPIO_PIN_MAP). */
#define BOARD_P1(n) (32u + (n))

#if defined(BOARD_SL_GW_A)

/* E73-2G4M08S1C pad numbers in hardware/gateway. WIZ850io polled. */
#define BOARD_NAME    "SL-GW-A (E73 nRF52840)"
#define PIN_ETH_SCK   22          /* U1.34 */
#define PIN_ETH_MOSI  20          /* U1.32 */
#define PIN_ETH_MISO  BOARD_P1(0) /* U1.36 */
#define PIN_ETH_CS    24          /* U1.35 */
#define PIN_ETH_RST   BOARD_P1(2) /* U1.38 */
#define PIN_LED_NET   13          /* U1.33 */

#elif defined(BOARD_PCA10056)

#define BOARD_NAME    "nRF52840 DK (PCA10056)"
#define PIN_ETH_SCK   BOARD_P1(15)
#define PIN_ETH_MOSI  BOARD_P1(13)
#define PIN_ETH_MISO  BOARD_P1(14)
#define PIN_ETH_CS    BOARD_P1(12)
#define PIN_ETH_RST   BOARD_P1(2)
#define PIN_ETH_INT   BOARD_P1(1)

#define PIN_LED_NET   13
#define PIN_LED_CLOCK 14
#define PIN_LED_LOCKS 15
#define PIN_LED_SETUP 16

#elif defined(BOARD_PCA10040)

#define BOARD_NAME    "nRF52 DK (PCA10040)"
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

#else
#error "define BOARD_PCA10056 (nRF52840 DK) or BOARD_PCA10040 (nRF52 DK): make BOARD=..."
#endif

#define PIN_UART_TX   6
#define PIN_UART_RX   8

/* W5500 sockets */
#define SOCK_MQTT 0
#define SOCK_SNTP 1
#define SOCK_DHCP 2

#endif
