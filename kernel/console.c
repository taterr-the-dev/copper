#include <autoconf.h>
#include <kernel/console.h>
#include <kernel/klog.h>
#include <kernel/arch.h>
#include <drivers/fbcon.h>
#ifdef CONFIG_SERIAL_UART
#include <drivers/serial.h>
#endif
#ifdef CONFIG_VGA_TEXT
#include <drivers/vga.h>
#endif
#include <kernel/spinlock.h>

DEFINE_SPINLOCK(console_lock);
static char con_capture_buf[KLOG_MSG_MAX];
static size_t con_capture_len;

void con_init(void) {
#ifdef CONFIG_SERIAL_UART
  serial_init();
#endif
#ifdef CONFIG_VGA_TEXT
  vga_init();
#endif
  spinlock_init(&console_lock);
}
static void __con_putc(char c) {
#ifdef CONFIG_SERIAL_UART
  serial_putc(c);
#endif
#ifdef CONFIG_VGA_TEXT
  vga_putc(c);
#endif
  fbcon_putc(c);
}
static void __con_capture(char c) {
  if (c == '\r')
    return;
  if (c == '\n') {
    if (con_capture_len) {
      klog_ingest_line(con_capture_buf, con_capture_len);
      con_capture_len = 0;
    }
    return;
  }
  if (con_capture_len >= KLOG_MSG_MAX - 1) {
    klog_ingest_line(con_capture_buf, con_capture_len);
    con_capture_len = 0;
  }
  con_capture_buf[con_capture_len++] = c;
}

void con_putc(char c) {
  uint64_t flags;
  spin_lock_irqsave(&console_lock, &flags);
  __con_putc(c);
  __con_capture(c);
  spin_unlock_irqrestore(&console_lock, flags);
}

void con_puts_raw(const char *s) {
  uint64_t flags;
  spin_lock_irqsave(&console_lock, &flags);
  while (*s)
    __con_putc(*s++);
  spin_unlock_irqrestore(&console_lock, flags);
}

void con_write_raw(const char *s, size_t n) {
  uint64_t flags;
  spin_lock_irqsave(&console_lock, &flags);
  for (size_t i = 0; i < n; i++)
    __con_putc(s[i]);
  spin_unlock_irqrestore(&console_lock, flags);
}

void con_puts(const char *s) {
  uint64_t flags;
  spin_lock_irqsave(&console_lock, &flags);
  while (*s) {
    __con_putc(*s);
    __con_capture(*s);
    s++;
  }
  spin_unlock_irqrestore(&console_lock, flags);
}

void console_bust_lock(void) { console_lock.locked = 0; }
