/* Serial console on the DK's VCOM0 (UARTE20, 115200 8N1): log lines and
 * the bench commands (main.c). */
#ifndef CONSOLE_H
#define CONSOLE_H

#include <stdbool.h>
#include <zephyr/sys/printk.h>

/* Interrupt-driven line input on the zephyr,console UART. on_input runs
 * in the UART interrupt when a line is complete (wakes the main loop). */
void console_init(void (*on_input)(void));
/* The console UART came up (device ready). When it did not, main.c blinks
 * LED2 fast: nothing printed on VCOM0 is then a firmware problem, not the
 * terminal. */
bool console_ready(void);
/* A complete input line (without CR/LF), or NULL. */
const char *console_line(void);

#define LOG(fmt, ...) printk(fmt "\r\n", ##__VA_ARGS__)

#endif
