#ifndef _KERNEL_CONSOLE_H
#define _KERNEL_CONSOLE_H
#include <kernel/types.h>
void con_init(void);
void con_putc(char c);
void con_puts(const char *s);
void con_puts_raw(const char *s);
void con_write_raw(const char *s, size_t n);
void console_bust_lock(void);
#endif
