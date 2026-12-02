/*
 * Serial console on the DK's virtual COM port (115200 8N1): log lines and
 * the provisioning commands (see cli.c, docs/gateway/nrf52-w5500.md).
 */
#ifndef CONSOLE_H
#define CONSOLE_H

#include <stddef.h>

void console_init(void);
void console_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* A complete input line (without CR/LF), or NULL. */
const char *console_line(void);

#define LOG(...) console_printf(__VA_ARGS__)

#endif
