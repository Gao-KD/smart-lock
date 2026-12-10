#include "console.h"

#include <stdarg.h>
#include <stdio.h>

#include "app_error.h"
#include "app_uart.h"
#include "board_nrf52.h"
#include "nrf.h"
#include "nrf_uart.h"


static char line[160];
static size_t line_n;
static bool line_ready;

static void uart_evt(app_uart_evt_t *e)
{
    (void)e; /* polled from the main loop */
}

void console_init(void)
{
    const app_uart_comm_params_t p = {
        .rx_pin_no = PIN_UART_RX,
        .tx_pin_no = PIN_UART_TX,
        .rts_pin_no = UART_PIN_DISCONNECTED,
        .cts_pin_no = UART_PIN_DISCONNECTED,
        .flow_control = APP_UART_FLOW_CONTROL_DISABLED,
        .use_parity = false,
        .baud_rate = NRF_UART_BAUDRATE_115200,
    };
    uint32_t err;
    APP_UART_FIFO_INIT(&p, 256, 512, uart_evt, APP_IRQ_PRIORITY_LOWEST, err);
    APP_ERROR_CHECK(err);
}

void console_printf(const char *fmt, ...)
{
    char b[200];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b, sizeof(b) - 2, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n > sizeof(b) - 3) n = (int)sizeof(b) - 3;
    b[n++] = '\r';
    b[n++] = '\n';
    for (int i = 0; i < n; i++) {
        if (app_uart_put((uint8_t)b[i]) != NRF_SUCCESS) break; /* FIFO full: drop the rest */
    }
}

void console_panic(const char *fmt, ...)
{
    static char b[200]; /* RAM: EasyDMA reads from here */
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b + 2, sizeof(b) - 4, fmt, ap);
    va_end(ap);
    if (n < 0) n = 0;
    if ((size_t)n > sizeof(b) - 5) n = (int)sizeof(b) - 5;
    b[0] = '\r', b[1] = '\n'; /* after whatever partial line was on the wire */
    n += 2;
    b[n++] = '\r';
    b[n++] = '\n';
    if (!NRF_UARTE0->ENABLE) return;
    NRF_UARTE0->INTENCLR = 0xFFFFFFFFu;
    NRF_UARTE0->EVENTS_TXSTOPPED = 0;
    NRF_UARTE0->TASKS_STOPTX = 1;
    for (volatile uint32_t i = 0; i < 100000u && !NRF_UARTE0->EVENTS_TXSTOPPED; i++) {
    }
    NRF_UARTE0->EVENTS_ENDTX = 0;
    NRF_UARTE0->TXD.PTR = (uint32_t)b;
    NRF_UARTE0->TXD.MAXCNT = (uint32_t)n;
    NRF_UARTE0->TASKS_STARTTX = 1;
    for (volatile uint32_t i = 0; i < 4000000u && !NRF_UARTE0->EVENTS_ENDTX; i++) {
    }
}

const char *console_line(void)
{
    uint8_t c;
    if (line_ready) {
        line_ready = false;
        line_n = 0;
    }
    while (app_uart_get(&c) == NRF_SUCCESS) {
        if (c == '\r' || c == '\n') {
            if (!line_n) continue;
            line[line_n] = 0;
            line_ready = true;
            (void)app_uart_put('\r');
            (void)app_uart_put('\n');
            return line;
        }
        if ((c == 8 || c == 127) && line_n) {
            line_n--;
            continue;
        }
        if (c >= 32 && line_n < sizeof(line) - 1) {
            line[line_n++] = (char)c;
            (void)app_uart_put(c); /* echo */
        }
    }
    return NULL;
}
