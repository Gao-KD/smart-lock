/*
 * W5500 on SPI (WIZnet ioLibrary_Driver): link, DHCP or static address, the
 * TCP connection to the MQTT broker and SNTP over UDP. Polled from the main
 * loop; never blocks for more than a few milliseconds.
 */
#ifndef ETH_W5500_H
#define ETH_W5500_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    bool     dhcp;
    uint8_t  ip[4], mask[4], gw[4], dns[4]; /* static addressing */
    uint8_t  broker[4];
    uint16_t port;
    uint8_t  ntp[4];
} eth_cfg_t;

typedef enum { ETH_TCP_NONE = 0, ETH_TCP_OPENED, ETH_TCP_CLOSED } eth_tcp_evt_t;

/* false if no W5500 answers on the SPI bus. */
bool eth_init(const eth_cfg_t *cfg);
/* true once the W5500 answered; eth_poll keeps probing every 5 s until then. */
bool eth_present(void);
/* Console wiring checks: MISO line, manual SPI, 1/4/8 MHz (keeps the
 * fastest that works); hold sck|mosi|cs|rst at 0|1, or "off". */
void eth_diag(void);
bool eth_pin(const char *name, const char *level);
/* Every loop: link, DHCP, TCP state, SNTP. Returns an event for the TCP
 * connection (opened / closed by the peer or a timeout). */
eth_tcp_evt_t eth_poll(uint32_t now_ms);
/* 1 s tick for the DHCP lease timer. */
void eth_second(void);

bool eth_link_up(void);
bool eth_ip_ready(void);
/* TCP to the broker: opens in the background (eth_poll reports it). */
void eth_tcp_open(uint32_t now_ms);
void eth_tcp_close(void);
bool eth_tcp_is_open(void);
int  eth_tcp_send(const uint8_t *d, size_t n); /* all n bytes or -1 */
int  eth_tcp_recv(uint8_t *d, size_t cap);    /* bytes waiting, 0 if none */

/* Wall clock from SNTP: Unix ms, 0 until the first answer. */
int64_t eth_unix_ms(uint32_t now_ms);
const uint8_t *eth_ip(void);

#endif
