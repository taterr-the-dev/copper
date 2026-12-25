#include <kernel/klog.h>
#include <kernel/console.h>
#include <kernel/spinlock.h>
#include <kernel/string.h>
#include <kernel/interrupts.h>

#define KLOG_MAX_RECORDS 256

struct klog_record {
    uint64_t seq;
    uint64_t tick;
    uint16_t len;
    uint8_t level;
    char text[KLOG_MSG_MAX];
};

static struct klog_record klog_records[KLOG_MAX_RECORDS];
DEFINE_SPINLOCK(klog_lock);
static uint32_t klog_head;
static uint32_t klog_count;
static uint64_t klog_next_seq = 1;
static uint64_t klog_syslog_cursor = 1;
static volatile int klog_ready;

struct kfmt {
    char *buf;
    size_t size;
    size_t pos;
};

static void kf_putc(struct kfmt *o, char c) {
    if (o->buf && o->size && o->pos + 1 < o->size)
        o->buf[o->pos] = c;
    o->pos++;
}

static void kf_write(struct kfmt *o, const char *s, size_t n) {
    for (size_t i = 0; i < n; i++)
        kf_putc(o, s[i]);
}

static void kf_repeat(struct kfmt *o, char c, size_t n) {
    while (n--)
        kf_putc(o, c);
}

static size_t kfmt_utoa(uint64_t v, unsigned int base, int upper, char *out) {
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    char rev[32];
    size_t n = 0;
    if (!v)
        rev[n++] = '0';
    while (v) {
        rev[n++] = digits[v % base];
        v /= base;
    }
    for (size_t i = 0; i < n; i++)
        out[i] = rev[n - 1 - i];
    return n;
}

static void kfmt_number(struct kfmt *o, uint64_t u, int negative,
                        unsigned int base, int upper, int left, int zero,
                        int width, const char *prefix) {
    char tmp[40];
    char pfx[8];
    size_t plen = 0;
    if (negative)
        pfx[plen++] = '-';
    while (prefix && *prefix && plen < sizeof(pfx))
        pfx[plen++] = *prefix++;
    size_t n = kfmt_utoa(u, base, upper, tmp);
    size_t total = plen + n;
    size_t pad = (width > 0 && (size_t)width > total) ? (size_t)width - total : 0;
    if (!left && !zero)
        kf_repeat(o, ' ', pad);
    kf_write(o, pfx, plen);
    if (!left && zero)
        kf_repeat(o, '0', pad);
    kf_write(o, tmp, n);
    if (left)
        kf_repeat(o, ' ', pad);
}

int kvsnprintf(char *buf, size_t size, const char *fmt, __builtin_va_list ap) {
    struct kfmt o = { buf, size, 0 };
    if (!fmt)
        fmt = "(null)";
    while (*fmt) {
        if (*fmt != '%') {
            kf_putc(&o, *fmt++);
            continue;
        }
        fmt++;
        if (*fmt == '%') {
            kf_putc(&o, '%');
            fmt++;
            continue;
        }
        int left = 0, zero = 0, width = 0, lng = 0, prec = -1;
        while (*fmt == '-' || *fmt == '0' || *fmt == '+' || *fmt == ' ') {
            if (*fmt == '-')
                left = 1;
            else if (*fmt == '0')
                zero = 1;
            fmt++;
        }
        while (*fmt >= '0' && *fmt <= '9') {
            width = width * 10 + (*fmt - '0');
            fmt++;
        }
        if (*fmt == '.') {
            fmt++;
            prec = 0;
            while (*fmt >= '0' && *fmt <= '9') {
                prec = prec * 10 + (*fmt - '0');
                fmt++;
            }
        }
        if (*fmt == 'l') {
            fmt++;
            if (*fmt == 'l') {
                lng = 2;
                fmt++;
            } else {
                lng = 1;
            }
        } else if (*fmt == 'z') {
            lng = 3;
            fmt++;
        } else if (*fmt == 'h') {
            fmt++;
            if (*fmt == 'h')
                fmt++;
        }
        char spec = *fmt ? *fmt++ : 0;
        if (!spec)
            break;
        switch (spec) {
        case 'c': {
            int c = __builtin_va_arg(ap, int);
            kf_putc(&o, (char)c);
            break;
        }
        case 's': {
            const char *s = __builtin_va_arg(ap, const char *);
            if (!s)
                s = "(null)";
            size_t n = strlen(s);
            if (prec >= 0 && n > (size_t)prec)
                n = (size_t)prec;
            size_t pad = (width > 0 && (size_t)width > n) ? (size_t)width - n : 0;
            if (!left)
                kf_repeat(&o, ' ', pad);
            kf_write(&o, s, n);
            if (left)
                kf_repeat(&o, ' ', pad);
            break;
        }
        case 'd':
        case 'i': {
            int64_t v;
            if (lng == 2)
                v = __builtin_va_arg(ap, long long);
            else if (lng == 1)
                v = __builtin_va_arg(ap, long);
            else if (lng == 3)
                v = (int64_t)__builtin_va_arg(ap, size_t);
            else
                v = __builtin_va_arg(ap, int);
            uint64_t u;
            int neg = 0;
            if (v < 0) {
                neg = 1;
                u = (uint64_t)(-(v + 1)) + 1;
            } else {
                u = (uint64_t)v;
            }
            kfmt_number(&o, u, neg, 10, 0, left, zero, width, 0);
            break;
        }
        case 'u':
        case 'x':
        case 'X': {
            uint64_t u;
            if (lng == 2 || lng == 3)
                u = __builtin_va_arg(ap, uint64_t);
            else if (lng == 1)
                u = __builtin_va_arg(ap, unsigned long);
            else
                u = __builtin_va_arg(ap, unsigned int);
            unsigned int base = spec == 'u' ? 10 : 16;
            kfmt_number(&o, u, 0, base, spec == 'X', left, zero, width, 0);
            break;
        }
        case 'p': {
            uint64_t p = (uint64_t)__builtin_va_arg(ap, void *);
            kfmt_number(&o, p, 0, 16, 0, left, zero, width, "0x");
            break;
        }
        default:
            kf_putc(&o, '%');
            kf_putc(&o, spec);
            break;
        }
    }
    if (buf && size) {
        size_t end = o.pos < size ? o.pos : size - 1;
        buf[end] = '\0';
    }
    return (int)o.pos;
}

int ksnprintf(char *buf, size_t size, const char *fmt, ...) {
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    int n = kvsnprintf(buf, size, fmt, ap);
    __builtin_va_end(ap);
    return n;
}

static const char *klog_label(int level) {
    switch (level) {
    case KLOG_DEBUG: return "[DEBUG] ";
    case KLOG_LOG: return "[LOG] ";
    case KLOG_INFO: return "[INFO] ";
    case KLOG_SUCCESS: return "[SUCCESS] ";
    case KLOG_WARN: return "[WARN] ";
    case KLOG_ERROR: return "[ERROR] ";
    case KLOG_CRIT: return "[CRIT] ";
    default: return "[LOG] ";
    }
}

static int klog_pri(int level) {
    switch (level) {
    case KLOG_CRIT: return 2;
    case KLOG_ERROR: return 3;
    case KLOG_WARN: return 4;
    case KLOG_SUCCESS: return 5;
    case KLOG_LOG: return 5;
    case KLOG_INFO: return 6;
    case KLOG_DEBUG: return 7;
    default: return 6;
    }
}

static int klog_level_for_line(const char *line, size_t len) {
    if (len >= 4 && memcmp(line, "[!!]", 4) == 0)
        return KLOG_ERROR;
    if (len >= 7 && memcmp(line, "[ERROR]", 7) == 0)
        return KLOG_ERROR;
    if (len >= 6 && memcmp(line, "[CRIT]", 6) == 0)
        return KLOG_CRIT;
    if (len >= 6 && memcmp(line, "[WARN]", 6) == 0)
        return KLOG_WARN;
    if (len >= 4 && memcmp(line, "[OK]", 4) == 0)
        return KLOG_SUCCESS;
    if (len >= 9 && memcmp(line, "[SUCCESS]", 9) == 0)
        return KLOG_SUCCESS;
    if (len >= 7 && memcmp(line, "[DEBUG]", 7) == 0)
        return KLOG_DEBUG;
    return KLOG_LOG;
}

void klog_init(void) {
    spinlock_init(&klog_lock);
    klog_head = 0;
    klog_count = 0;
    klog_next_seq = 1;
    klog_syslog_cursor = 1;
    __atomic_store_n(&klog_ready, 1, __ATOMIC_RELEASE);
}

void klog_bust_lock(void) {
    klog_lock.locked = 0;
    klog_lock.owner_pc = 0;
}

static void klog_commit_line(int level, const char *text, size_t len) {
    if (!text || !len || !__atomic_load_n(&klog_ready, __ATOMIC_ACQUIRE))
        return;
    while (len > 0 && (text[len - 1] == '\n' || text[len - 1] == '\r'))
        len--;
    if (!len)
        return;
    if (len > KLOG_MSG_MAX - 1)
        len = KLOG_MSG_MAX - 1;
    uint64_t flags;
    spin_lock_irqsave(&klog_lock, &flags);
    struct klog_record *r = &klog_records[klog_head];
    r->seq = klog_next_seq++;
    r->tick = timer_ticks;
    r->level = (uint8_t)level;
    r->len = (uint16_t)len;
    memcpy(r->text, text, len);
    r->text[len] = '\0';
    klog_head = (klog_head + 1) % KLOG_MAX_RECORDS;
    if (klog_count < KLOG_MAX_RECORDS)
        klog_count++;
    spin_unlock_irqrestore(&klog_lock, flags);
}

void klog_ingest_line(const char *line, size_t len) {
    if (!line || !len || !__atomic_load_n(&klog_ready, __ATOMIC_ACQUIRE))
        return;
    if (len > KLOG_MSG_MAX - 1)
        len = KLOG_MSG_MAX - 1;
    int level = klog_level_for_line(line, len);
    klog_commit_line(level, line, len);
}

void klog_vprintf(int level, const char *fmt, __builtin_va_list ap) {
    char body[KLOG_MSG_MAX];
    kvsnprintf(body, sizeof(body), fmt, ap);
    char line[KLOG_MSG_MAX + 32];
    ksnprintf(line, sizeof(line), "%s%s", klog_label(level), body);
    size_t len = strlen(line);
    while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
        line[--len] = '\0';
    klog_commit_line(level, line, len);
    if (len) {
        if (len + 1 < sizeof(line)) {
            line[len++] = '\n';
            line[len] = '\0';
        }
        con_puts_raw(line);
    }
}

void klog_printf(int level, const char *fmt, ...) {
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    klog_vprintf(level, fmt, ap);
    __builtin_va_end(ap);
}

void klog_write(int level, const char *msg) {
    if (!msg)
        return;
    klog_printf(level, "%s", msg);
}

void klog(const char *fmt, ...) {
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    klog_vprintf(KLOG_LOG, fmt, ap);
    __builtin_va_end(ap);
}

void kprint(const char *fmt, ...) {
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    klog_vprintf(KLOG_INFO, fmt, ap);
    __builtin_va_end(ap);
}

void kdebug(const char *fmt, ...) {
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    klog_vprintf(KLOG_DEBUG, fmt, ap);
    __builtin_va_end(ap);
}

void kinfo(const char *fmt, ...) {
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    klog_vprintf(KLOG_INFO, fmt, ap);
    __builtin_va_end(ap);
}

void ksuccess(const char *fmt, ...) {
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    klog_vprintf(KLOG_SUCCESS, fmt, ap);
    __builtin_va_end(ap);
}

void kwarn(const char *fmt, ...) {
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    klog_vprintf(KLOG_WARN, fmt, ap);
    __builtin_va_end(ap);
}

void kerror(const char *fmt, ...) {
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    klog_vprintf(KLOG_ERROR, fmt, ap);
    __builtin_va_end(ap);
}

void kcrit(const char *fmt, ...) {
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    klog_vprintf(KLOG_CRIT, fmt, ap);
    __builtin_va_end(ap);
}

static int64_t klog_read_locked(uint64_t *cursor, char *buf, size_t len,
                                int dev_format) {
    size_t out = 0;
    uint64_t next = *cursor;
    if (klog_count) {
        uint32_t start = (klog_head + KLOG_MAX_RECORDS - klog_count) %
                         KLOG_MAX_RECORDS;
        for (uint32_t i = 0; i < klog_count; i++) {
            struct klog_record *r =
                &klog_records[(start + i) % KLOG_MAX_RECORDS];
            if (*cursor && r->seq < *cursor)
                continue;
            char line[KLOG_MSG_MAX + 64];
            size_t pos = 0;
            if (dev_format) {
                int hn = ksnprintf(line, sizeof(line), "<%d>,%llu,%llu,-;",
                                   klog_pri(r->level),
                                   (unsigned long long)r->seq,
                                   (unsigned long long)(r->tick * 10000ULL));
                if (hn < 0)
                    hn = 0;
                if ((size_t)hn >= sizeof(line))
                    hn = (int)sizeof(line) - 1;
                pos = (size_t)hn;
                size_t copy = r->len;
                if (pos + copy + 1 >= sizeof(line))
                    copy = sizeof(line) - 1 - pos;
                if (copy)
                    memcpy(line + pos, r->text, copy);
                pos += copy;
            } else {
                size_t copy = r->len;
                if (copy + 2 > sizeof(line))
                    copy = sizeof(line) - 2;
                if (copy)
                    memcpy(line, r->text, copy);
                pos = copy;
            }
            if (pos == 0 || line[pos - 1] != '\n') {
                if (pos + 1 < sizeof(line))
                    line[pos++] = '\n';
            }
            line[pos] = '\0';
            if (pos > len - out)
                break;
            memcpy(buf + out, line, pos);
            out += pos;
            next = r->seq + 1;
            if (dev_format)
                break;
        }
    }
    if (out)
        *cursor = next;
    return (int64_t)out;
}

int64_t klog_read(uint64_t *cursor, char *buf, size_t len, int dev_format) {
    if (!cursor || !buf || !len)
        return -1;
    if (!__atomic_load_n(&klog_ready, __ATOMIC_ACQUIRE))
        return 0;
    uint64_t flags;
    spin_lock_irqsave(&klog_lock, &flags);
    int64_t ret = klog_read_locked(cursor, buf, len, dev_format);
    spin_unlock_irqrestore(&klog_lock, flags);
    return ret;
}

int64_t klog_syslog_read(char *buf, size_t len) {
    if (!buf || !len)
        return 0;
    if (!__atomic_load_n(&klog_ready, __ATOMIC_ACQUIRE))
        return 0;
    uint64_t flags;
    spin_lock_irqsave(&klog_lock, &flags);
    int64_t ret = klog_read_locked(&klog_syslog_cursor, buf, len, 0);
    spin_unlock_irqrestore(&klog_lock, flags);
    return ret;
}

int64_t klog_syslog_read_all(char *buf, size_t len, int clear) {
    if (!buf || !len)
        return 0;
    if (!__atomic_load_n(&klog_ready, __ATOMIC_ACQUIRE))
        return 0;
    uint64_t cursor = 0;
    uint64_t flags;
    spin_lock_irqsave(&klog_lock, &flags);
    int64_t ret = klog_read_locked(&cursor, buf, len, 0);
    if (clear) {
        klog_head = 0;
        klog_count = 0;
        klog_syslog_cursor = klog_next_seq;
    }
    spin_unlock_irqrestore(&klog_lock, flags);
    return ret;
}

int64_t klog_syslog_clear(void) {
    if (!__atomic_load_n(&klog_ready, __ATOMIC_ACQUIRE))
        return 0;
    uint64_t flags;
    spin_lock_irqsave(&klog_lock, &flags);
    klog_head = 0;
    klog_count = 0;
    klog_syslog_cursor = klog_next_seq;
    spin_unlock_irqrestore(&klog_lock, flags);
    return 0;
}

int64_t klog_syslog_unread(void) {
    if (!__atomic_load_n(&klog_ready, __ATOMIC_ACQUIRE))
        return 0;
    uint64_t flags;
    spin_lock_irqsave(&klog_lock, &flags);
    size_t total = 0;
    if (klog_count) {
        uint32_t start = (klog_head + KLOG_MAX_RECORDS - klog_count) %
                         KLOG_MAX_RECORDS;
        for (uint32_t i = 0; i < klog_count; i++) {
            struct klog_record *r =
                &klog_records[(start + i) % KLOG_MAX_RECORDS];
            if (klog_syslog_cursor && r->seq < klog_syslog_cursor)
                continue;
            total += (size_t)r->len + 1;
        }
    }
    spin_unlock_irqrestore(&klog_lock, flags);
    return (int64_t)total;
}

int64_t klog_syslog_size(void) {
    return (int64_t)KLOG_MAX_RECORDS * KLOG_MSG_MAX;
}

static int klog_level_from_pri(int pri) {
    if (pri <= 1)
        return KLOG_CRIT;
    if (pri <= 3)
        return KLOG_ERROR;
    if (pri == 4)
        return KLOG_WARN;
    if (pri <= 5)
        return KLOG_LOG;
    if (pri == 6)
        return KLOG_INFO;
    return KLOG_DEBUG;
}

int64_t klog_user_write(const char *buf, size_t len) {
    if (!buf || !len)
        return 0;
    int level = KLOG_INFO;
    size_t off = 0;
    if (len >= 3 && buf[0] == '<' && buf[2] == '>') {
        if (buf[1] >= '0' && buf[1] <= '7') {
            level = klog_level_from_pri(buf[1] - '0');
            off = 3;
        }
    } else if (len >= 2 && buf[0] == '<' && buf[1] == '>') {
        off = 2;
    }
    size_t n = len - off;
    if (n > KLOG_MSG_MAX - 1)
        n = KLOG_MSG_MAX - 1;
    char msg[KLOG_MSG_MAX];
    if (n)
        memcpy(msg, buf + off, n);
    while (n > 0 && (msg[n - 1] == '\n' || msg[n - 1] == '\r'))
        n--;
    if (n) {
        msg[n] = '\0';
        klog_commit_line(level, msg, n);
        char out[KLOG_MSG_MAX + 1];
        memcpy(out, msg, n);
        out[n++] = '\n';
        out[n] = '\0';
        con_puts_raw(out);
    }
    return (int64_t)len;
}
