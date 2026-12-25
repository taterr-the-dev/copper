#ifndef _KERNEL_KLOG_H
#define _KERNEL_KLOG_H

#include <kernel/types.h>

#define KLOG_MSG_MAX 240

enum klog_level {
    KLOG_DEBUG = 0,
    KLOG_LOG,
    KLOG_INFO,
    KLOG_SUCCESS,
    KLOG_WARN,
    KLOG_ERROR,
    KLOG_CRIT
};

void klog_init(void);
void klog_write(int level, const char *msg);
void klog_printf(int level, const char *fmt, ...);
void klog_vprintf(int level, const char *fmt, __builtin_va_list ap);
void klog_ingest_line(const char *line, size_t len);
void klog_bust_lock(void);

void klog(const char *fmt, ...);
void kprint(const char *fmt, ...);
void kdebug(const char *fmt, ...);
void kinfo(const char *fmt, ...);
void ksuccess(const char *fmt, ...);
void kwarn(const char *fmt, ...);
void kerror(const char *fmt, ...);
void kcrit(const char *fmt, ...);

int kvsnprintf(char *buf, size_t size, const char *fmt, __builtin_va_list ap);
int ksnprintf(char *buf, size_t size, const char *fmt, ...);
int64_t klog_read(uint64_t *cursor, char *buf, size_t len, int dev_format);
int64_t klog_user_write(const char *buf, size_t len);
int64_t klog_syslog_read(char *buf, size_t len);
int64_t klog_syslog_read_all(char *buf, size_t len, int clear);
int64_t klog_syslog_clear(void);
int64_t klog_syslog_unread(void);
int64_t klog_syslog_size(void);

#endif
