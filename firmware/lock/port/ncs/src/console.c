/* Console line input, see console.h. Output goes through printk. */
#include "console.h"

#include <string.h>
#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>

#define LINE_MAX 160

static const struct device *const uart = DEVICE_DT_GET(DT_CHOSEN(zephyr_console));
static char rx[LINE_MAX], line[LINE_MAX];
static size_t rx_len;
static volatile bool line_ready;
static void (*notify)(void);

static void uart_isr(const struct device *dev, void *user)
{
    ARG_UNUSED(user);
    uint8_t c;
    while (uart_irq_update(dev) && uart_irq_rx_ready(dev)) {
        if (uart_fifo_read(dev, &c, 1) != 1) break;
        if (c == '\r' || c == '\n') {
            if (!rx_len) continue;
            if (!line_ready) { /* main loop took the last one */
                memcpy(line, rx, rx_len);
                line[rx_len] = 0;
                line_ready = true;
                if (notify) notify();
            }
            rx_len = 0;
        } else if ((c == 8 || c == 127) && rx_len) {
            rx_len--;
        } else if (c >= 32 && rx_len < LINE_MAX - 1) {
            rx[rx_len++] = (char)c;
        }
    }
}

void console_init(void (*on_input)(void))
{
    notify = on_input;
    if (!device_is_ready(uart)) return;
    uart_irq_callback_user_data_set(uart, uart_isr, NULL);
    uart_irq_rx_enable(uart);
}

bool console_ready(void) { return device_is_ready(uart); }

const char *console_line(void)
{
    static char out[LINE_MAX];
    if (!line_ready) return NULL;
    memcpy(out, line, sizeof(out));
    line_ready = false;
    return out;
}
