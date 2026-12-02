#include "console.h"

#include <stdarg.h>
#include <stdio.h>

#include "app_error.h"
#include "app_uart.h"
#include "board_nrf52.h"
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
