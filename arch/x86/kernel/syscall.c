#include <autoconf.h>
#include <drivers/blkdev.h>
#include <kernel/console.h>
#include <kernel/klog.h>
#include <kernel/kmalloc.h>
#include <kernel/msr.h>
#include <kernel/proc.h>
#include <kernel/string.h>
#include <kernel/syscall.h>
#include <kernel/fs.h>
#ifdef CONFIG_VM
#include <kernel/pmm.h>
#include <kernel/vm.h>
#include <kernel/smp.h>
#endif
#include <kernel/acpi.h>
#include <kernel/fd.h>
#include <kernel/time.h>
struct fdent fdtables[MAX_PROCS][MAXFD];
static spinlock_t fd_locks[MAX_PROCS] __attribute__((aligned(64)));
static int fd_locks_ready;
void fd_locks_init(void) {
  if (__atomic_load_n(&fd_locks_ready, __ATOMIC_ACQUIRE))
    return;
  for (int i = 0; i < MAX_PROCS; i++)
    spinlock_init(&fd_locks[i]);
  __atomic_store_n(&fd_locks_ready, 1, __ATOMIC_RELEASE);
}
spinlock_t *fd_lock_of(int pid) {
  if (pid < 0 || pid >= MAX_PROCS)
    pid = 0;
  return &fd_locks[pid];
}
static inline int fd_tgid(void) {
  int p = current ? current->tgid : 0;
  if (p < 0 || p >= MAX_PROCS)
    p = 0;
  return p;
}
extern volatile uint64_t timer_ticks;
#ifdef CONFIG_TTY
#include <drivers/tty.h>
struct tty *console_tty = NULL;
int console_tty_write(struct tty *t, const char *b, size_t l) {
  (void)t;
  con_write_raw(b, l);
  return l;
}
#endif
#define BRK_BASE 0x0000100000000000ULL
#define O_CREAT 00000100
#define O_EXCL 00000200
#define O_TRUNC 00001000
#define O_WRONLY 00000001
#define O_RDWR 00000002
#define O_APPEND 00002000
#define O_CLOEXEC  02000000
#define O_NONBLOCK 0x800
#define O_NOFOLLOW 0x20000
#define O_DIRECTORY 00200000
#define O_TMPFILE (020000000 | O_DIRECTORY)
#define AT_FDCWD -100
#define AT_SYMLINK_NOFOLLOW 0x100
#define AT_REMOVEDIR 0x200
#define AT_SYMLINK_FOLLOW 0x400
#define FD_CLOEXEC 1
#define F_DUPFD         0
#define F_GETFD         1
#define F_SETFD         2
#define F_GETFL         3
#define F_SETFL         4
#define F_GETLK         5
#define F_SETLK         6
#define F_SETLKW        7
#define F_DUPFD_CLOEXEC 1030
#define F_RDLCK         0
#define F_WRLCK         1
#define F_UNLCK         2

#ifdef CONFIG_NET
extern int64_t sys_setsockopt(int, int, int, const void *, int);
extern int64_t sys_socket(int, int, int);
extern int64_t sys_bind(int, const void *, int);
extern int64_t sys_sendto(int, const void *, size_t, int, const void *, int);
extern int64_t sys_recvfrom(int, void *, size_t, int, void *, int *);
extern int64_t sys_sendmsg(int, const void *, int);
extern int64_t sys_recvmsg(int, void *, int);
extern int64_t sys_sendmmsg(int, void *, unsigned int, int);
extern int64_t sys_recvmmsg(int, void *, unsigned int, int, const void *);
extern int64_t sys_getsockname(int, void *, int *);
extern int64_t sys_getpeername(int, void *, int *);
extern int64_t sys_getsockopt(int, int, int, void *, int *);
extern int64_t sys_connect(int, const void *, int);
extern int64_t sys_listen(int, int);
extern int64_t sys_accept(int, void *, int *);
extern int64_t sys_accept4(int, void *, int *, int);
extern int64_t sys_tcp_read(int, void *, size_t);
extern int64_t sys_tcp_write(int, const void *, size_t);
extern int64_t sys_shutdown(int, int);
extern int net_socket_readable(int fd);
extern int net_socket_writable(int fd);
extern int net_socket_events(int fd);
extern void net_poll_rx(void);
extern int tcp_get_pcb(int fd);
extern int tcp_readable(int pcb_idx);
extern int tcp_writable(int pcb_idx);
#endif
extern int kbd_read(char *, int);
extern void syscall_entry(void);
extern void hex64(uint64_t v);
static inline uint64_t rdtsc(void) {
  uint32_t a, d;
  __asm__ volatile("rdtsc" : "=a"(a), "=d"(d));
  return ((uint64_t)d << 32) | a;
}
void put_u64(uint64_t v) {
  char t[21];
  int i = 0;
  if (!v)
    t[i++] = '0';
  while (v) {
    t[i++] = '0' + v % 10;
    v /= 10;
  }
  while (i)
    con_putc(t[--i]);
}
static void copy_str(char *d, const char *s, size_t n) {
  size_t i = 0;
  for (; i + 1 < n && s[i]; i++)
    d[i] = s[i];
  for (; i < n; i++)
    d[i] = 0;
}
uint64_t debug_syscall_ret;
struct pipe_buf {
  int refs;
  char data[4096];
  int read_pos;
  int write_pos;
  int count;
  int write_closed;
  int read_refs;
  int write_refs;
};

#define EFD_SEMAPHORE 1
#define EFD_CLOEXEC O_CLOEXEC
#define EFD_NONBLOCK O_NONBLOCK
#define EVENTFD_COUNT_MAX 0xfffffffffffffffeULL

struct eventfd_ctx {
  int refs;
  uint64_t count;
  int semaphore;
};

#define USER_SPACE_LIMIT 0x0000800000000000ULL
static inline bool access_ok(const void *ptr, size_t size) {
  uint64_t addr = (uint64_t)ptr;
  if (size == 0)
    return true;
  if (addr >= USER_SPACE_LIMIT)
    return false;
  if (size > USER_SPACE_LIMIT - addr)
    return false;
#ifdef CONFIG_VM
  if (!current || current->pid == 0 || !current->cr3)
    return true;
  return vm_user_range_ok(current->cr3, addr, size) != 0;
#else
  return true;
#endif
}

__attribute__((unused)) static size_t safe_strnlen(const char *s, size_t maxlen) {
  size_t len = 0;
  while (len < maxlen && s[len] != '\0')
    len++;
  return len;
}

static int64_t resolve_user_at(int dfd, const char *p, int flags,
                               char *out, size_t outsz) {
  if (!p || !access_ok(p, 1))
    return -EFAULT;
  return vfs_resolve_at(dfd, p, flags, out, outsz);
}

static int64_t eventfd_read_ctx(struct eventfd_ctx *ctx, void *b, size_t n,
                                int nonblock) {
  if (n < 8)
    return -EINVAL;
  if (!ctx)
    return -EBADF;
  if (!access_ok(b, 8))
    return -EFAULT;
  for (;;) {
    if (ctx->count > 0) {
      uint64_t v;
      if (ctx->semaphore) {
        v = 1;
        ctx->count--;
      } else {
        v = ctx->count;
        ctx->count = 0;
      }
      memcpy(b, &v, 8);
      return 8;
    }
    if (nonblock)
      return -EAGAIN;
    if (signal_interrupt())
      return -EINTR;
    yield();
  }
}

static int64_t eventfd_write_ctx(struct eventfd_ctx *ctx, const void *b,
                                 size_t n, int nonblock) {
  if (n < 8)
    return -EINVAL;
  if (!ctx)
    return -EBADF;
  if (!access_ok(b, 8))
    return -EFAULT;
  uint64_t add;
  memcpy(&add, b, 8);
  if (add == 0xffffffffffffffffULL)
    return -EINVAL;
  for (;;) {
    if (add <= EVENTFD_COUNT_MAX - ctx->count) {
      ctx->count += add;
      return 8;
    }
    if (nonblock)
      return -EAGAIN;
    if (signal_interrupt())
      return -EINTR;
    yield();
  }
}

static int copy_user_string(const char *src, char *dst, size_t max) {
  if (!src || !access_ok(src, 1))
    return -EFAULT;
  for (size_t i = 0; i < max; i++) {
    if (!access_ok(src + i, 1))
      return -EFAULT;
    dst[i] = src[i];
    if (!dst[i])
      return 0;
  }
  return -ENAMETOOLONG;
}

static int64_t sys_getpid(void) { return current ? current->tgid : 0; }
static int64_t sys_gettid(void) { return current ? current->pid : 0; }
static int64_t sys_getppid(void) {
  return current ? proc_getppid() : 0;
}
static int64_t sys_getuid(void) { return current ? current->uid : 0; }
static int64_t sys_getgid(void) { return current ? current->gid : 0; }
static int64_t sys_geteuid(void) { return current ? current->euid : 0; }
static int64_t sys_getegid(void) { return current ? current->egid : 0; }
static int64_t sys_setsid(void) { return proc_setsid(); }
static int64_t sys_setpgid(int pid, int pgid) {
  return proc_setpgid(pid, pgid);
}
static int64_t sys_getpgrp(void) { return proc_getpgrp(); }
static int64_t sys_getpgid(int pid) { return proc_getpgid(pid); }
static int64_t sys_getsid(int pid) { return proc_getsid(pid); }
static int64_t sys_getpriority(int which, int who) {
  return proc_getpriority(which, who);
}
static int64_t sys_setpriority(int which, int who, int prio) {
  return proc_setpriority(which, who, prio);
}
static int64_t sys_sched_getscheduler(int pid) {
  return proc_sched_getscheduler(pid);
}
static int64_t sys_sched_setscheduler(int pid, int policy, const void *param) {
  if (!param || !access_ok(param, sizeof(int)))
    return -EFAULT;
  if (*(const int *)param != 0)
    return -EINVAL;
  return proc_sched_setscheduler(pid, policy);
}
static int64_t sys_sched_getparam(int pid, void *param) {
  if (!param || !access_ok(param, sizeof(int)))
    return -EFAULT;
  int64_t r = proc_sched_getscheduler(pid);
  if (r < 0)
    return r;
  *(int *)param = 0;
  return 0;
}
static int64_t sys_sched_setparam(int pid, const void *param) {
  if (!param || !access_ok(param, sizeof(int)))
    return -EFAULT;
  if (*(const int *)param != 0)
    return -EINVAL;
  int64_t policy = proc_sched_getscheduler(pid);
  if (policy < 0)
    return policy;
  return proc_sched_setscheduler(pid, (int)policy);
}
static int64_t sys_sched_priority(int policy, int max) {
  if (policy == SCHED_NORMAL || policy == SCHED_BATCH)
    return 0;
  (void)max;
  return -EINVAL;
}

static int64_t sys_setuid(uint32_t u) {
  if (!current) return -EPERM;
  if (current->euid == 0) {
    current->uid = u;
    current->euid = u;
    current->suid = u;
  } else if (u == current->uid || u == current->suid || u == current->euid) {
    current->euid = u;
  } else {
    return -EPERM;
  }
  return 0;
}

static int64_t sys_setgid(uint32_t g) {
  if (!current) return -EPERM;
  if (current->euid == 0) {
    current->gid = g;
    current->egid = g;
    current->sgid = g;
  } else if (g == current->gid || g == current->sgid || g == current->egid) {
    current->egid = g;
  } else {
    return -EPERM;
  }
  return 0;
}

static int euid_allowed(uint32_t v) {
  if (!current) return 0;
  if (current->euid == 0) return 1;
  return v == current->uid || v == current->euid || v == current->suid;
}

static int egid_allowed(uint32_t v) {
  if (!current) return 0;
  if (current->euid == 0) return 1;
  return v == current->gid || v == current->egid || v == current->sgid;
}

static int64_t sys_setreuid(uint32_t r, uint32_t e) {
  if (!current) return -EPERM;
  if (current->euid != 0) {
    if (r != (uint32_t)-1 && !euid_allowed(r)) return -EPERM;
    if (e != (uint32_t)-1 && !euid_allowed(e)) return -EPERM;
  }
  uint32_t olde = current->euid;
  if (r != (uint32_t)-1) current->uid = r;
  if (e != (uint32_t)-1) current->euid = e;
  if (current->euid != 0 && (r != (uint32_t)-1 || e != olde))
    current->suid = current->euid;
  return 0;
}

static int64_t sys_setregid(uint32_t r, uint32_t e) {
  if (!current) return -EPERM;
  if (current->euid != 0) {
    if (r != (uint32_t)-1 && !egid_allowed(r)) return -EPERM;
    if (e != (uint32_t)-1 && !egid_allowed(e)) return -EPERM;
  }
  uint32_t olde = current->egid;
  if (r != (uint32_t)-1) current->gid = r;
  if (e != (uint32_t)-1) current->egid = e;
  if (current->euid != 0 && (r != (uint32_t)-1 || e != olde))
    current->sgid = current->egid;
  return 0;
}

static int64_t sys_setresuid(uint32_t r, uint32_t e, uint32_t s) {
  if (!current) return -EPERM;
  if (current->euid != 0) {
    if (r != (uint32_t)-1 && !euid_allowed(r)) return -EPERM;
    if (e != (uint32_t)-1 && !euid_allowed(e)) return -EPERM;
    if (s != (uint32_t)-1 && !euid_allowed(s)) return -EPERM;
  }
  if (r != (uint32_t)-1) current->uid = r;
  if (e != (uint32_t)-1) current->euid = e;
  if (s != (uint32_t)-1) current->suid = s;
  return 0;
}

static int64_t sys_setresgid(uint32_t r, uint32_t e, uint32_t s) {
  if (!current) return -EPERM;
  if (current->euid != 0) {
    if (r != (uint32_t)-1 && !egid_allowed(r)) return -EPERM;
    if (e != (uint32_t)-1 && !egid_allowed(e)) return -EPERM;
    if (s != (uint32_t)-1 && !egid_allowed(s)) return -EPERM;
  }
  if (r != (uint32_t)-1) current->gid = r;
  if (e != (uint32_t)-1) current->egid = e;
  if (s != (uint32_t)-1) current->sgid = s;
  return 0;
}

static int64_t sys_getresuid(uint32_t *r, uint32_t *e, uint32_t *s) {
  if (!access_ok(r, sizeof(uint32_t)) || !access_ok(e, sizeof(uint32_t)) ||
      !access_ok(s, sizeof(uint32_t)))
    return -EFAULT;
  *r = current ? current->uid : 0;
  *e = current ? current->euid : 0;
  *s = current ? current->suid : 0;
  return 0;
}

static int64_t sys_getresgid(uint32_t *r, uint32_t *e, uint32_t *s) {
  if (!access_ok(r, sizeof(uint32_t)) || !access_ok(e, sizeof(uint32_t)) ||
      !access_ok(s, sizeof(uint32_t)))
    return -EFAULT;
  *r = current ? current->gid : 0;
  *e = current ? current->egid : 0;
  *s = current ? current->sgid : 0;
  return 0;
}

static inline char *cwd_of(void);

static int64_t sys_chroot(const char *p) {
  if (!current)
    return -EPERM;
  if (current->euid != 0)
    return -EPERM;
  char abs[256];
  int64_t rr = resolve_user_at(AT_FDCWD, p, VFS_FOLLOW, abs, sizeof(abs));
  if (rr)
    return rr;
  size_t rl = strlen(abs);
  if (rl >= sizeof(current->root))
    return -ENAMETOOLONG;
  struct fs_file f;
  int or = vfs_open_resolved(abs, &f);
  if (or)
    return or;
  int isdir = (f.mode & 0170000) == 0040000;
  vfs_close(&f);
  if (!isdir)
    return -ENOTDIR;
  memcpy(current->root, abs, rl + 1);
  current->rootlen = (uint32_t)rl;
  char *cwd = cwd_of();
  if (strncmp(cwd, abs, rl) != 0 || (cwd[rl] && cwd[rl] != '/')) {
    memcpy(cwd, abs, rl + 1);
  }
  return 0;
}

static char cwd_table[MAX_PROCS][256];
static int cwd_initialized = 0;

static void cwd_init(void) {
  if (cwd_initialized)
    return;
  for (int i = 0; i < MAX_PROCS; i++) {
    cwd_table[i][0] = '/';
    cwd_table[i][1] = '\0';
  }
  cwd_initialized = 1;
}

static inline char *cwd_of(void) {
  cwd_init();
  int p = current ? current->tgid : 0;
  if (p < 0 || p >= MAX_PROCS)
    p = 0;
  return cwd_table[p];
}

void resolve_path(const char *p, char *out, size_t out_size) {
  if (!access_ok(p, 1)) {
    out[0] = 0;
    return;
  }

  static char temp[512];
  size_t t_len = 0;
  size_t root_len = (current && current->rootlen) ? current->rootlen : 1;
  if (root_len >= sizeof(temp) - 1)
    root_len = 1;

  if (p[0] == '/') {
    const char *root = (current && current->rootlen) ? current->root : "/";
    memcpy(temp, root, root_len);
    temp[root_len] = '\0';
    t_len = root_len;
  } else {
    char *cwd = cwd_of();
    size_t cwd_len = strlen(cwd);
    if (cwd_len >= sizeof(temp) - 1) {
      out[0] = 0;
      return;
    }
    memcpy(temp, cwd, cwd_len);
    t_len = cwd_len;
  }

  const char *ptr = p;
  while (*ptr) {
    if (*ptr == '/') { ptr++; continue; }
    const char *start = ptr;
    while (*ptr && *ptr != '/') ptr++;
    size_t len = ptr - start;
    if (len == 1 && start[0] == '.') {
      continue;
    } else if (len == 2 && start[0] == '.' && start[1] == '.') {
      if (t_len > root_len) {
        t_len--;
        while (t_len > root_len && temp[t_len - 1] != '/') t_len--;
        if (t_len < root_len) t_len = root_len;
        temp[t_len] = '\0';
      }
    } else {
      if (t_len == 0 || temp[t_len - 1] != '/') {
        if (t_len < sizeof(temp) - 1) temp[t_len++] = '/';
      }
      for (size_t i = 0; i < len && t_len < sizeof(temp) - 1; i++) {
        temp[t_len++] = start[i];
      }
      temp[t_len] = '\0';
    }
  }

  if (t_len == 0) {
    out[0] = '/';
    out[1] = '\0';
  } else {
    size_t copy_len = t_len;
    if (copy_len >= out_size) copy_len = out_size - 1;
    memcpy(out, temp, copy_len);
    out[copy_len] = '\0';
  }
}

struct fdent *fdtable_of(void) {
  int p = current ? current->tgid : 0;
  if (p < 0 || p >= MAX_PROCS)
    p = 0;
  return fdtables[p];
}
#define fdtable (fdtable_of())
const char *proc_get_fd_path(int fd) {
  if (fd < 0 || fd >= MAXFD)
    return NULL;
  struct fdent *ft = fdtable_of();
  if (!ft[fd].used)
    return NULL;
  return ft[fd].path;
}
static int fd_alloc_from_locked(int minfd) {
  struct fdent *ft = fdtable_of();
  if (minfd < 3)
    minfd = 3;
  for (int i = minfd; i < MAXFD; i++)
    if (!ft[i].used) {
      ft[i].used = 1;
      return i;
    }
  return -EMFILE;
}

static int fd_alloc_locked(void) { return fd_alloc_from_locked(3); }

static int64_t sys_eventfd2(unsigned int initval, int flags) {
  if (flags & ~(EFD_SEMAPHORE | EFD_CLOEXEC | EFD_NONBLOCK))
    return -EINVAL;
  struct eventfd_ctx *ctx = kmalloc(sizeof(*ctx));
  if (!ctx)
    return -ENOMEM;
  memset(ctx, 0, sizeof(*ctx));
  ctx->refs = 1;
  ctx->count = initval;
  ctx->semaphore = (flags & EFD_SEMAPHORE) != 0;
  int pid = fd_tgid();
  uint64_t irq;
  spin_lock_irqsave(fd_lock_of(pid), &irq);
  int fd = fd_alloc_locked();
  if (fd < 0) {
    spin_unlock_irqrestore(fd_lock_of(pid), irq);
    kfree(ctx);
    return fd;
  }
  struct fdent *e = &fdtables[pid][fd];
  memset(e, 0, sizeof(*e));
  e->used = 1;
  e->flags = O_RDWR | (flags & (EFD_CLOEXEC | EFD_NONBLOCK));
  e->f.priv = ctx;
  e->f.mode = 0100600;
  copy_str(e->path, "/eventfd", 128);
  spin_unlock_irqrestore(fd_lock_of(pid), irq);
  return fd;
}

static int64_t sys_eventfd(unsigned int initval) {
  return sys_eventfd2(initval, 0);
}

#define LOCK_SH 1
#define LOCK_EX 2
#define LOCK_NB 4
#define LOCK_UN 8

struct flock_state {
  int refs;
  int type;
  uint8_t kind;
  void *ops;
  void *sb;
  void *priv;
  uint64_t ino;
  uint32_t dev_major;
  uint32_t dev_minor;
  struct flock_state *next;
};

static spinlock_t flock_lock = SPINLOCK_INIT;
static struct flock_state *flock_states;

static void flock_key_init(struct flock_state *st, struct fdent *e) {
  struct fs_file *f = &e->f;
  st->kind = 0;
  st->ops = f->ops;
  st->sb = f->sb;
  st->priv = f->priv;
  st->ino = f->ino;
  st->dev_major = f->dev_major;
  st->dev_minor = f->dev_minor;
  if ((strcmp(e->path, "/pipe/read") == 0 ||
       strcmp(e->path, "/pipe/write") == 0) &&
      f->priv) {
    st->kind = 1;
  } else if (f->ops &&
             (f->sb || f->ino || f->dev_major || f->dev_minor)) {
    st->kind = 2;
  }
}

static int flock_same_file(const struct flock_state *a,
                           const struct flock_state *b) {
  if (a->kind == 0 || a->kind != b->kind)
    return 0;
  if (a->kind == 1)
    return a->priv == b->priv;
  return a->ops == b->ops && a->sb == b->sb && a->ino == b->ino &&
         a->dev_major == b->dev_major && a->dev_minor == b->dev_minor;
}

static int flock_wake_waiters_locked(void) {
  int woken = 0;
  uint64_t flags;
  spin_lock_irqsave(&sched_lock, &flags);
  struct task *head = sched_task_head();
  struct task *t = head->next;
  while (t != head) {
    if (t->state == T_BLOCKED && t->flock_waiting) {
      t->flock_waiting = 0;
      sched_wake_locked(t);
      woken++;
    }
    t = t->next;
  }
  spin_unlock_irqrestore(&sched_lock, flags);
  return woken;
}

static void flock_get_ref(struct flock_state *st) {
  if (!st)
    return;
  uint64_t flags;
  spin_lock_irqsave(&flock_lock, &flags);
  st->refs++;
  spin_unlock_irqrestore(&flock_lock, flags);
}

static void flock_put_state(struct flock_state *st) {
  if (!st)
    return;
  int free_it = 0;
  int woken = 0;
  uint64_t flags;
  spin_lock_irqsave(&flock_lock, &flags);
  if (st->refs > 0)
    st->refs--;
  if (st->refs == 0) {
    struct flock_state **pp = &flock_states;
    while (*pp && *pp != st)
      pp = &(*pp)->next;
    if (*pp == st)
      *pp = st->next;
    st->type = 0;
    st->next = NULL;
    free_it = 1;
    woken = flock_wake_waiters_locked();
  }
  spin_unlock_irqrestore(&flock_lock, flags);
  if (woken)
    sched_kick_idle();
  if (free_it)
    kfree(st);
}

static void flock_release_entry(struct fdent *e) {
  struct flock_state *st = e->flock;
  if (!st)
    return;
  e->flock = NULL;
  flock_put_state(st);
}

static int64_t sys_flock(int fd, int op) {
  if (fd < 0 || fd >= MAXFD)
    return -EBADF;
  if (op & ~(LOCK_SH | LOCK_EX | LOCK_UN | LOCK_NB))
    return -EINVAL;
  int nb = (op & LOCK_NB) != 0;
  int base = op & ~LOCK_NB;
  if (base != LOCK_SH && base != LOCK_EX && base != LOCK_UN)
    return -EINVAL;

  struct flock_state *cand = NULL;
  if (base != LOCK_UN) {
    cand = kmalloc(sizeof *cand);
    if (!cand)
      return -ENOMEM;
    memset(cand, 0, sizeof *cand);
  }

  int pid = fd_tgid();
  struct flock_state *st = NULL;
  uint64_t fflags;
  uint64_t fl;
  spin_lock_irqsave(fd_lock_of(pid), &fflags);
  if (!fdtables[pid][fd].used) {
    spin_unlock_irqrestore(fd_lock_of(pid), fflags);
    kfree(cand);
    return -EBADF;
  }
  struct fdent *e = &fdtables[pid][fd];
  spin_lock_irqsave(&flock_lock, &fl);
  st = e->flock;
  if (!st) {
    if (base == LOCK_UN) {
      spin_unlock_irqrestore(&flock_lock, fl);
      spin_unlock_irqrestore(fd_lock_of(pid), fflags);
      kfree(cand);
      return 0;
    }
    st = cand;
    cand = NULL;
    st->refs = 1;
    flock_key_init(st, e);
    st->next = flock_states;
    flock_states = st;
    e->flock = st;
  }
  st->refs++;
  spin_unlock_irqrestore(&flock_lock, fl);
  spin_unlock_irqrestore(fd_lock_of(pid), fflags);
  kfree(cand);

  int64_t ret = 0;
  for (;;) {
    int need_wake = 0;
    int woken = 0;
    spin_lock_irqsave(&flock_lock, &fl);
    if (base == LOCK_UN) {
      if (st->type != 0) {
        st->type = 0;
        need_wake = 1;
      }
      if (need_wake)
        woken = flock_wake_waiters_locked();
      spin_unlock_irqrestore(&flock_lock, fl);
      if (woken)
        sched_kick_idle();
      ret = 0;
      break;
    }
    if (st->type == base) {
      spin_unlock_irqrestore(&flock_lock, fl);
      ret = 0;
      break;
    }
    int conflict = 0;
    struct flock_state *o = flock_states;
    while (o) {
      if (o != st && o->type != 0 && flock_same_file(o, st) &&
          (o->type == LOCK_EX || base == LOCK_EX)) {
        conflict = 1;
        break;
      }
      o = o->next;
    }
    if (!conflict) {
      st->type = base;
      woken = flock_wake_waiters_locked();
      spin_unlock_irqrestore(&flock_lock, fl);
      if (woken)
        sched_kick_idle();
      ret = 0;
      break;
    }
    if (st->type != 0 && st->type != base) {
      st->type = 0;
      need_wake = 1;
    }
    if (need_wake)
      woken = flock_wake_waiters_locked();
    if (nb) {
      spin_unlock_irqrestore(&flock_lock, fl);
      if (woken)
        sched_kick_idle();
      ret = -EAGAIN;
      break;
    }
    uint64_t sflags;
    spin_lock_irqsave(&sched_lock, &sflags);
    if (signal_interrupt()) {
      spin_unlock_irqrestore(&sched_lock, sflags);
      spin_unlock_irqrestore(&flock_lock, fl);
      if (woken)
        sched_kick_idle();
      ret = -EINTR;
      break;
    }
    current->flock_waiting = 1;
    current->state = T_BLOCKED;
    spin_unlock(&sched_lock);
    spin_unlock(&flock_lock);
    if (woken)
      sched_kick_idle();
    schedule();
    irq_restore(fl);
    spin_lock_irqsave(&sched_lock, &sflags);
    current->flock_waiting = 0;
    spin_unlock_irqrestore(&sched_lock, sflags);
  }
  flock_put_state(st);
  return ret;
}

struct kflock {
  int16_t l_type;
  int16_t l_whence;
  int64_t l_start;
  int64_t l_len;
  int32_t l_pid;
  int32_t pad;
};

#define FCNTL_MAX_LOCKS 256

struct fcntl_key {
  uint8_t kind;
  void *ops;
  void *sb;
  void *priv;
  uint64_t ino;
  uint32_t dev_major;
  uint32_t dev_minor;
};

struct fcntl_lock {
  uint8_t used;
  uint8_t type;
  int32_t owner;
  uint64_t start;
  uint64_t end;
  struct fcntl_key key;
};

struct fcntl_fdinfo {
  int flags;
  uint64_t pos;
  uint64_t size;
  struct fcntl_key key;
};

static struct fcntl_lock fcntl_locks[FCNTL_MAX_LOCKS];
static spinlock_t fcntl_lock = SPINLOCK_INIT;

static void fcntl_key_init(struct fcntl_key *k, struct fdent *e) {
  struct fs_file *f = &e->f;
  memset(k, 0, sizeof(*k));
  k->ops = f->ops;
  k->sb = f->sb;
  k->priv = f->priv;
  k->ino = f->ino;
  k->dev_major = f->dev_major;
  k->dev_minor = f->dev_minor;
  if ((strcmp(e->path, "/pipe/read") == 0 ||
       strcmp(e->path, "/pipe/write") == 0) &&
      f->priv) {
    k->kind = 1;
  } else if (f->ops &&
             (f->sb || f->ino || f->dev_major || f->dev_minor)) {
    k->kind = 2;
  }
}

static int fcntl_key_equal(const struct fcntl_key *a,
                           const struct fcntl_key *b) {
  if (a->kind == 0 || a->kind != b->kind)
    return 0;
  if (a->kind == 1)
    return a->priv == b->priv;
  return a->ops == b->ops && a->sb == b->sb && a->ino == b->ino &&
         a->dev_major == b->dev_major && a->dev_minor == b->dev_minor;
}

static int fcntl_wake_waiters_locked(void) {
  int woken = 0;
  uint64_t flags;
  spin_lock_irqsave(&sched_lock, &flags);
  struct task *head = sched_task_head();
  struct task *t = head->next;
  while (t != head) {
    if (t->state == T_BLOCKED && t->fcntl_waiting) {
      t->fcntl_waiting = 0;
      sched_wake_locked(t);
      woken++;
    }
    t = t->next;
  }
  spin_unlock_irqrestore(&sched_lock, flags);
  return woken;
}

static int fcntl_range(const struct kflock *fl, uint64_t base, uint64_t size,
                       uint64_t *start_out, uint64_t *end_out) {
  int64_t b;
  if (fl->l_whence == 0) {
    b = 0;
  } else if (fl->l_whence == 1) {
    if (base > (uint64_t)INT64_MAX)
      return -EOVERFLOW;
    b = (int64_t)base;
  } else if (fl->l_whence == 2) {
    if (size > (uint64_t)INT64_MAX)
      return -EOVERFLOW;
    b = (int64_t)size;
  } else {
    return -EINVAL;
  }
  if (fl->l_start > 0 && b > INT64_MAX - fl->l_start)
    return -EOVERFLOW;
  if (fl->l_start < 0 && b < INT64_MIN - fl->l_start)
    return -EOVERFLOW;
  int64_t st = b + fl->l_start;
  if (st < 0 || fl->l_len < 0)
    return -EINVAL;
  uint64_t start = (uint64_t)st;
  uint64_t end;
  if (fl->l_len == 0) {
    end = UINT64_MAX;
  } else {
    uint64_t len = (uint64_t)fl->l_len;
    if (start > UINT64_MAX - len)
      end = UINT64_MAX;
    else
      end = start + len;
  }
  *start_out = start;
  *end_out = end;
  return 0;
}

static int fcntl_check_access(int flags, int type) {
  if (type == F_RDLCK && (flags & 3) == 1)
    return -EBADF;
  if (type == F_WRLCK && (flags & 3) == 0)
    return -EBADF;
  return 0;
}

static struct fcntl_lock *fcntl_find_conflict(int owner,
                                              const struct fcntl_key *key,
                                              uint64_t start, uint64_t end,
                                              int type) {
  for (int i = 0; i < FCNTL_MAX_LOCKS; i++) {
    struct fcntl_lock *l = &fcntl_locks[i];
    if (!l->used || l->owner == owner || !fcntl_key_equal(&l->key, key))
      continue;
    if (start < l->end && l->start < end &&
        (l->type == F_WRLCK || type == F_WRLCK))
      return l;
  }
  return NULL;
}

static int fcntl_apply_locked(int owner, const struct fcntl_key *key,
                              int type, uint64_t start, uint64_t end,
                              int *changed) {
  *changed = 0;
  int free_slots = 0;
  int freed = 0;
  int split = 0;
  int covered = 0;
  for (int i = 0; i < FCNTL_MAX_LOCKS; i++) {
    struct fcntl_lock *l = &fcntl_locks[i];
    if (!l->used) {
      free_slots++;
      continue;
    }
    if (l->owner != owner || !fcntl_key_equal(&l->key, key))
      continue;
    if (!(l->start < end && start < l->end))
      continue;
    if (type != F_UNLCK && l->type == type) {
      if (l->start <= start && l->end >= end)
        covered = 1;
      continue;
    }
    if (l->start >= start && l->end <= end)
      freed++;
    else if (l->start < start && l->end > end)
      split = 1;
  }
  if (covered)
    return 0;
  int need = (type != F_UNLCK ? 1 : 0) + split;
  if (need > free_slots + freed)
    return -ENOLCK;

  struct fcntl_lock right;
  int has_right = 0;
  for (int i = 0; i < FCNTL_MAX_LOCKS; i++) {
    struct fcntl_lock *l = &fcntl_locks[i];
    if (!l->used || l->owner != owner || !fcntl_key_equal(&l->key, key))
      continue;
    if (!(l->start < end && start < l->end))
      continue;
    if (type != F_UNLCK && l->type == type)
      continue;
    if (l->start >= start && l->end <= end) {
      l->used = 0;
      *changed = 1;
    } else if (l->start < start && l->end > end) {
      right = *l;
      right.start = end;
      l->end = start;
      has_right = 1;
      *changed = 1;
    } else if (l->start < start) {
      l->end = start;
      *changed = 1;
    } else {
      l->start = end;
      *changed = 1;
    }
  }
  if (has_right) {
    for (int i = 0; i < FCNTL_MAX_LOCKS; i++) {
      if (!fcntl_locks[i].used) {
        fcntl_locks[i] = right;
        fcntl_locks[i].used = 1;
        break;
      }
    }
  }
  if (type != F_UNLCK) {
    for (int i = 0; i < FCNTL_MAX_LOCKS; i++) {
      if (!fcntl_locks[i].used) {
        struct fcntl_lock *l = &fcntl_locks[i];
        l->used = 1;
        l->type = (uint8_t)type;
        l->owner = owner;
        l->start = start;
        l->end = end;
        l->key = *key;
        *changed = 1;
        break;
      }
    }
  }
  int merged = 1;
  while (merged) {
    merged = 0;
    for (int i = 0; i < FCNTL_MAX_LOCKS; i++) {
      struct fcntl_lock *a = &fcntl_locks[i];
      if (!a->used)
        continue;
      for (int j = i + 1; j < FCNTL_MAX_LOCKS; j++) {
        struct fcntl_lock *b = &fcntl_locks[j];
        if (!b->used || a->owner != b->owner || a->type != b->type ||
            !fcntl_key_equal(&a->key, &b->key))
          continue;
        if (!(a->start <= b->end && b->start <= a->end))
          continue;
        if (b->start < a->start)
          a->start = b->start;
        if (b->end > a->end)
          a->end = b->end;
        b->used = 0;
        *changed = 1;
        merged = 1;
      }
    }
  }
  return 0;
}

static void fcntl_release_key(int owner, const struct fcntl_key *key) {
  if (key->kind == 0)
    return;
  int changed = 0;
  uint64_t flags;
  spin_lock_irqsave(&fcntl_lock, &flags);
  for (int i = 0; i < FCNTL_MAX_LOCKS; i++) {
    struct fcntl_lock *l = &fcntl_locks[i];
    if (l->used && l->owner == owner && fcntl_key_equal(&l->key, key)) {
      l->used = 0;
      changed = 1;
    }
  }
  int woken = 0;
  if (changed)
    woken = fcntl_wake_waiters_locked();
  spin_unlock_irqrestore(&fcntl_lock, flags);
  if (woken)
    sched_kick_idle();
}

static void fcntl_release_entry(int owner, struct fdent *e) {
  struct fcntl_key key;
  fcntl_key_init(&key, e);
  fcntl_release_key(owner, &key);
}

static void fcntl_release_owner(int owner) {
  int changed = 0;
  uint64_t flags;
  spin_lock_irqsave(&fcntl_lock, &flags);
  for (int i = 0; i < FCNTL_MAX_LOCKS; i++) {
    struct fcntl_lock *l = &fcntl_locks[i];
    if (l->used && l->owner == owner) {
      l->used = 0;
      changed = 1;
    }
  }
  int woken = 0;
  if (changed)
    woken = fcntl_wake_waiters_locked();
  spin_unlock_irqrestore(&fcntl_lock, flags);
  if (woken)
    sched_kick_idle();
}

static int64_t fcntl_lock_cmd(int pid, const struct fcntl_fdinfo *info,
                              int cmd, void *arg) {
  if (!access_ok(arg, sizeof(struct kflock)))
    return -EFAULT;
  struct kflock fl;
  memcpy(&fl, arg, sizeof(fl));
  int type = fl.l_type;
  if (type != F_RDLCK && type != F_WRLCK && type != F_UNLCK)
    return -EINVAL;
  if (cmd == F_GETLK && type == F_UNLCK)
    return -EINVAL;
  uint64_t start, end;
  int rr = fcntl_range(&fl, info->pos, info->size, &start, &end);
  if (rr)
    return rr;
  if (cmd != F_GETLK) {
    if (type != F_UNLCK) {
      int ar = fcntl_check_access(info->flags, type);
      if (ar)
        return ar;
    }
    if (info->key.kind == 0)
      return type == F_UNLCK ? 0 : -EBADF;
  }
  if (cmd == F_GETLK) {
    struct fcntl_lock conflict;
    int have = 0;
    uint64_t lf;
    spin_lock_irqsave(&fcntl_lock, &lf);
    struct fcntl_lock *o =
        fcntl_find_conflict(pid, &info->key, start, end, type);
    if (o) {
      conflict = *o;
      have = 1;
    }
    spin_unlock_irqrestore(&fcntl_lock, lf);
    if (!have) {
      fl.l_type = F_UNLCK;
      memcpy(arg, &fl, sizeof(fl));
      return 0;
    }
    memset(&fl, 0, sizeof(fl));
    fl.l_type = (int16_t)conflict.type;
    fl.l_whence = 0;
    fl.l_start = (int64_t)conflict.start;
    fl.l_len = conflict.end == UINT64_MAX
                   ? 0
                   : (int64_t)(conflict.end - conflict.start);
    fl.l_pid = (int32_t)conflict.owner;
    memcpy(arg, &fl, sizeof(fl));
    return 0;
  }
  int wait = cmd == F_SETLKW;
  for (;;) {
    uint64_t lf;
    spin_lock_irqsave(&fcntl_lock, &lf);
    if (type == F_UNLCK) {
      int changed = 0;
      int rc = fcntl_apply_locked(pid, &info->key, type, start, end, &changed);
      if (rc) {
        spin_unlock_irqrestore(&fcntl_lock, lf);
        return rc;
      }
      int woken = changed ? fcntl_wake_waiters_locked() : 0;
      spin_unlock_irqrestore(&fcntl_lock, lf);
      if (woken)
        sched_kick_idle();
      return 0;
    }
    struct fcntl_lock *o =
        fcntl_find_conflict(pid, &info->key, start, end, type);
    if (!o) {
      int changed = 0;
      int rc = fcntl_apply_locked(pid, &info->key, type, start, end, &changed);
      if (rc) {
        spin_unlock_irqrestore(&fcntl_lock, lf);
        return rc;
      }
      int woken = changed ? fcntl_wake_waiters_locked() : 0;
      spin_unlock_irqrestore(&fcntl_lock, lf);
      if (woken)
        sched_kick_idle();
      return 0;
    }
    if (!wait) {
      spin_unlock_irqrestore(&fcntl_lock, lf);
      return -EAGAIN;
    }
    uint64_t sf;
    spin_lock_irqsave(&sched_lock, &sf);
    if (signal_interrupt()) {
      spin_unlock_irqrestore(&sched_lock, sf);
      spin_unlock_irqrestore(&fcntl_lock, lf);
      return -EINTR;
    }
    current->fcntl_waiting = 1;
    current->state = T_BLOCKED;
    spin_unlock(&sched_lock);
    spin_unlock(&fcntl_lock);
    schedule();
    irq_restore(lf);
    spin_lock_irqsave(&sched_lock, &sf);
    current->fcntl_waiting = 0;
    spin_unlock_irqrestore(&sched_lock, sf);
  }
}

static void epoll_forget_fd(int tgid, int fd);
static void epoll_release(int tgid, int fd);

int proc_get_task_cwd(int pid, char *buf, size_t sz) {
  if (pid < 0 || pid >= MAX_PROCS || sz == 0)
    return -1;
  cwd_init();
  strncpy(buf, cwd_table[pid], sz);
  buf[sz - 1] = '\0';
  return 0;
}

int proc_get_task_fd_path(int pid, int fd, char *buf, size_t sz) {
  if (pid < 0 || pid >= MAX_PROCS)
    return -1;
  if (fd < 0 || fd >= MAXFD || sz == 0)
    return -1;
  uint64_t flags;
  spin_lock_irqsave(fd_lock_of(pid), &flags);
  if (!fdtables[pid][fd].used) {
    spin_unlock_irqrestore(fd_lock_of(pid), flags);
    return -1;
  }
  strncpy(buf, fdtables[pid][fd].path, sz);
  buf[sz - 1] = '\0';
  spin_unlock_irqrestore(fd_lock_of(pid), flags);
  return 0;
}

void setup_std_fds(int pid) {
  if (pid < 0 || pid >= MAX_PROCS)
    return;
  fd_locks_init();

#ifdef CONFIG_TTY
  if (!console_tty) {
    static struct tty_ops console_ops = {.write = (void *)console_tty_write};
    console_tty = tty_alloc("console", &console_ops);
  }
#endif

  static const char *std_paths[3] = {"/dev/stdin", "/dev/stdout",
                                     "/dev/stderr"};
  for (int i = 0; i < 3; i++) {
    struct fs_file f;
    if (vfs_open(std_paths[i], &f) != 0)
      continue;
#ifdef CONFIG_TTY
    f.tty = console_tty;
#endif
    uint64_t flags;
    spin_lock_irqsave(fd_lock_of(pid), &flags);
    struct fdent *e = &fdtables[pid][i];
    memset(e, 0, sizeof(struct fdent));
    e->f = f;
    e->used = 1;
    copy_str(e->path, std_paths[i], 128);
    e->dir_idx = 0;
    spin_unlock_irqrestore(fd_lock_of(pid), flags);
  }
}

static int64_t sys_openat(int dfd, const char *p, int fl, int mo) {
  (void)mo;

  if ((fl & O_TMPFILE) == O_TMPFILE)
    return -EOPNOTSUPP;

  char full_path[256];
  int nofollow = (fl & O_NOFOLLOW) != 0;
  int excl = (fl & O_CREAT) && (fl & O_EXCL);
  int rflags = 0;
  if (excl || nofollow)
    rflags = (fl & O_CREAT) ? VFS_ALLOW_MISSING : 0;
  else
    rflags = VFS_FOLLOW | ((fl & O_CREAT) ? VFS_ALLOW_MISSING : 0);
  int64_t rr = resolve_user_at(dfd, p, rflags, full_path,
                               sizeof(full_path));
  if (rr)
    return rr;

  if (strcmp(full_path, "/dev/ptmx") == 0) {
    int pid = fd_tgid();
    uint64_t flags;
    spin_lock_irqsave(fd_lock_of(pid), &flags);
    int i = fd_alloc_locked();
    if (i >= 0) {
      memset(&fdtables[pid][i], 0, sizeof(struct fdent));
      fdtables[pid][i].used = 1;
    }
    spin_unlock_irqrestore(fd_lock_of(pid), flags);
    if (i < 0)
      return i;

    struct tty *master = pty_get_master();
    if (!master) {
      spin_lock_irqsave(fd_lock_of(pid), &flags);
      memset(&fdtables[pid][i], 0, sizeof(struct fdent));
      spin_unlock_irqrestore(fd_lock_of(pid), flags);
      return -ENOMEM;
    }

    spin_lock_irqsave(fd_lock_of(pid), &flags);
    struct fdent *e = &fdtables[pid][i];
    memset(e, 0, sizeof(struct fdent));
    e->used = 1;
    e->flags = fl;
    e->f.tty = master;
    e->f.mode = 0020666;
    copy_str(e->path, "/dev/ptmx", 128);
    spin_unlock_irqrestore(fd_lock_of(pid), flags);
    return i;
  }

  struct fdent ne;
  memset(&ne, 0, sizeof(ne));
  ne.flags = fl;

  struct fs_file probe;
  int exists = vfs_open_resolved(full_path, &probe) == 0;
  int is_symlink = 0;
  if (exists) {
    is_symlink = ((probe.mode & 0170000) == 0120000);
    vfs_close(&probe);
    if (excl)
      return -EEXIST;
    if (nofollow && is_symlink)
      return -ELOOP;
  }
  if ((fl & O_CREAT) && !exists) {
    int cr = vfs_create(full_path);
    if (cr != 0)
      return cr;
  } else if (!exists) {
    return -ENOENT;
  }

  int or = vfs_open_resolved(full_path, &ne.f);
  if (or)
    return or;

  int is_dir = (ne.f.mode & 0170000) == 0040000;
  if ((fl & O_DIRECTORY) && !is_dir) {
    vfs_close(&ne.f);
    return -ENOTDIR;
  }
  if (is_dir && (fl & 3) != 0) {
    vfs_close(&ne.f);
    return -EISDIR;
  }

  int am = 4;
  if ((fl & 3) == 1)
    am = 2;
  else if ((fl & 3) == 2)
    am = 6;
  if (fl & O_TRUNC)
    am |= 2;
  if (!vfs_check_perm(&ne.f, am)) {
    vfs_close(&ne.f);
    return -EACCES;
  }

  if ((fl & O_TRUNC) && (fl & 3) && ne.f.ops && ne.f.ops->truncate &&
      (ne.f.mode & 0170000) == 0100000) {
    int tr = vfs_truncate(&ne.f, 0);
    if (tr) {
      vfs_close(&ne.f);
      return tr;
    }
  }

#ifdef CONFIG_TTY
  if (strcmp(full_path, "/dev/stdin") == 0 ||
      strcmp(full_path, "/dev/stdout") == 0 ||
      strcmp(full_path, "/dev/stderr") == 0 ||
      strcmp(full_path, "/dev/console") == 0 ||
      strcmp(full_path, "/dev/tty") == 0) {
    if (!console_tty) {
      static struct tty_ops console_ops = {.write = (void *)console_tty_write};
      console_tty = tty_alloc("console", &console_ops);
    }
    if (console_tty)
      ne.f.tty = console_tty;
  }
#endif

  copy_str(ne.path, full_path, 128);
  ne.dir_idx = 0;
  ne.used = 1;

  int pid = fd_tgid();
  uint64_t flags;
  spin_lock_irqsave(fd_lock_of(pid), &flags);
  int i = fd_alloc_locked();
  if (i < 0) {
    spin_unlock_irqrestore(fd_lock_of(pid), flags);
    vfs_close(&ne.f);
    return i;
  }
  fdtables[pid][i] = ne;
  spin_unlock_irqrestore(fd_lock_of(pid), flags);
  return i;
}
static int64_t sys_readfd(int fd, void *b, size_t n) {
  if (fd < 0 || fd >= MAXFD)
    return -EBADF;
  if (!access_ok(b, n))
    return -EFAULT;
  if (current &&
      __atomic_load_n(&current->sig_pending, __ATOMIC_ACQUIRE)) {
    return -EINTR;
  }
  int pid = fd_tgid();
  uint64_t flags;
  char path[128];
  spin_lock_irqsave(fd_lock_of(pid), &flags);
  if (!fdtables[pid][fd].used) {
    spin_unlock_irqrestore(fd_lock_of(pid), flags);
    return -EBADF;
  }
#ifdef CONFIG_TTY
  if (fdtables[pid][fd].f.tty) {
    struct tty *tty = (struct tty *)fdtables[pid][fd].f.tty;
    spin_unlock_irqrestore(fd_lock_of(pid), flags);
    int ret = tty_read(tty, (char *)b, n);
    if (ret == 0 && current &&
        __atomic_load_n(&current->sig_pending, __ATOMIC_ACQUIRE)) {
      return -EINTR;
    }
    return ret;
  }
#endif
  copy_str(path, fdtables[pid][fd].path, 128);
  if (strcmp(path, "/dev/mice") == 0 ||
      strcmp(path, "/dev/input/mice") == 0) {
    spin_unlock_irqrestore(fd_lock_of(pid), flags);
    return vfs_read(&fdtables[pid][fd].f, b, n);
  }
  if (strcmp(path, "/eventfd") == 0) {
    struct eventfd_ctx *ctx = fdtables[pid][fd].f.priv;
    int nonblock = (fdtables[pid][fd].flags & O_NONBLOCK) != 0;
    spin_unlock_irqrestore(fd_lock_of(pid), flags);
    return eventfd_read_ctx(ctx, b, n, nonblock);
  }
  if (strcmp(path, "/pipe/read") == 0) {
    struct pipe_buf *pb = fdtables[pid][fd].f.priv;
    int nonblock = (fdtables[pid][fd].flags & O_NONBLOCK) != 0;
    spin_unlock_irqrestore(fd_lock_of(pid), flags);
    if (!pb)
      return 0;
    
    if (pb->count == 0) {
      if (pb->write_closed)
        return 0;
      if (nonblock)
        return -EAGAIN;
      while (pb->count == 0) {
        if (pb->write_closed)
          return 0;
        if (signal_interrupt())
          return -EINTR;
        yield();
      }
    }

    size_t to_read = n;
    if (to_read > (size_t)pb->count)
      to_read = pb->count;

    char *dst = (char *)b;
    for (size_t i = 0; i < to_read; i++) {
      dst[i] = pb->data[pb->read_pos];
      pb->read_pos = (pb->read_pos + 1) % 4096;
    }
    pb->count -= to_read;
    return to_read;
  }

#ifdef CONFIG_NET
  if (strncmp(path, "/net/", 5) == 0) {
    spin_unlock_irqrestore(fd_lock_of(pid), flags);
    return sys_recvfrom(fd, b, n, 0, NULL, NULL);
  }
#endif
  size_t chunk = n > 65536 ? 65536 : n;
  void *tmp = kmalloc(chunk ? chunk : 1);
  if (!tmp) {
    spin_unlock_irqrestore(fd_lock_of(pid), flags);
    return -ENOMEM;
  }
  int64_t ret = vfs_read(&fdtables[pid][fd].f, tmp, chunk);
  spin_unlock_irqrestore(fd_lock_of(pid), flags);
  if (ret > 0)
    memcpy(b, tmp, (size_t)ret);
  kfree(tmp);
  return ret;
}

static int64_t sys_writefd(int fd, const char *b, size_t n) {
  if (fd < 0 || fd >= MAXFD)
    return -EBADF;
  if (!access_ok(b, n))
    return -EFAULT;
  int pid = fd_tgid();
  for (;;) {
    uint64_t flags;
    char path[128];
    spin_lock_irqsave(fd_lock_of(pid), &flags);
    if (!fdtables[pid][fd].used) {
      spin_unlock_irqrestore(fd_lock_of(pid), flags);
      return -EBADF;
    }
#ifdef CONFIG_TTY
    if (fdtables[pid][fd].f.tty) {
      struct tty *tty = (struct tty *)fdtables[pid][fd].f.tty;
      spin_unlock_irqrestore(fd_lock_of(pid), flags);
      return tty_write(tty, b, n);
    }
#endif
    copy_str(path, fdtables[pid][fd].path, 128);
    if (strcmp(path, "/eventfd") == 0) {
      struct eventfd_ctx *ctx = fdtables[pid][fd].f.priv;
      int nonblock = (fdtables[pid][fd].flags & O_NONBLOCK) != 0;
      spin_unlock_irqrestore(fd_lock_of(pid), flags);
      return eventfd_write_ctx(ctx, b, n, nonblock);
    }
    if (strcmp(path, "/pipe/write") == 0) {
      struct pipe_buf *pb = fdtables[pid][fd].f.priv;
      int nonblock = (fdtables[pid][fd].flags & O_NONBLOCK) != 0;
      spin_unlock_irqrestore(fd_lock_of(pid), flags);
      if (!pb)
        return -EPIPE;

      if (nonblock) {
        if (pb->count == 4096)
          return -EAGAIN;
        size_t space = 4096 - pb->count;
        size_t to_write = n;
        if (to_write > space)
          to_write = space;
        if (to_write == 0)
          return -EAGAIN;

        const char *src = b;
        for (size_t i = 0; i < to_write; i++) {
          pb->data[pb->write_pos] = src[i];
          pb->write_pos = (pb->write_pos + 1) % 4096;
        }
        pb->count += to_write;
        return to_write;
      }

      size_t written = 0;
      while (written < n) {
        while (pb->count == 4096) {
          if (signal_interrupt())
            return written ? (int64_t)written : -EINTR;
          yield();
        }

        size_t space = 4096 - pb->count;
        size_t to_write = n - written;
        if (to_write > space)
          to_write = space;

        const char *src = b + written;
        for (size_t i = 0; i < to_write; i++) {
          pb->data[pb->write_pos] = src[i];
          pb->write_pos = (pb->write_pos + 1) % 4096;
        }
        pb->count += to_write;
        written += to_write;
      }
      return written;
    }

#ifdef CONFIG_NET
    if (strncmp(path, "/net/", 5) == 0) {
      spin_unlock_irqrestore(fd_lock_of(pid), flags);
      if (strncmp(path, "/net/tcp/", 9) == 0)
        return sys_tcp_write(fd, b, n);
      return sys_sendto(fd, b, n, 0, NULL, 0);
    }
#endif
    size_t chunk = n > 65536 ? 65536 : n;
    int append = (fdtables[pid][fd].flags & O_APPEND) != 0;
    void *tmp = kmalloc(chunk ? chunk : 1);
    if (!tmp) {
      spin_unlock_irqrestore(fd_lock_of(pid), flags);
      return -ENOMEM;
    }
    spin_unlock_irqrestore(fd_lock_of(pid), flags);
    memcpy(tmp, b, chunk);
    uint64_t append_size = 0;
    int append_ok = 0;
    if (append) {
      struct fs_file temp_f;
      if (vfs_open(path, &temp_f) == 0) {
        append_size = temp_f.size;
        vfs_close(&temp_f);
        append_ok = 1;
      }
    }
    spin_lock_irqsave(fd_lock_of(pid), &flags);
    if (!fdtables[pid][fd].used) {
      spin_unlock_irqrestore(fd_lock_of(pid), flags);
      kfree(tmp);
      return -EBADF;
    }
    char cur_path[128];
    copy_str(cur_path, fdtables[pid][fd].path, 128);
    if (fdtables[pid][fd].f.tty || strcmp(cur_path, path) != 0) {
      spin_unlock_irqrestore(fd_lock_of(pid), flags);
      kfree(tmp);
      continue;
    }
    if (append) {
      if (append_ok) {
        fdtables[pid][fd].f.pos = append_size;
        fdtables[pid][fd].f.size = append_size;
      } else {
        fdtables[pid][fd].f.pos = fdtables[pid][fd].f.size;
      }
    }
    int64_t ret = vfs_write(&fdtables[pid][fd].f, tmp, chunk);
    spin_unlock_irqrestore(fd_lock_of(pid), flags);
    kfree(tmp);
    return ret;
  }
}

void cleanup_process_fds(int pid) {
  if (pid < 0 || pid >= MAX_PROCS)
    return;

  extern struct tty *console_tty;

  for (int i = 0; i < MAXFD; i++) {
    struct fdent e;
    uint64_t flags;
    spin_lock_irqsave(fd_lock_of(pid), &flags);
    if (!fdtables[pid][i].used) {
      spin_unlock_irqrestore(fd_lock_of(pid), flags);
      continue;
    }
    e = fdtables[pid][i];
    memset(&fdtables[pid][i], 0, sizeof(struct fdent));
    spin_unlock_irqrestore(fd_lock_of(pid), flags);

    flock_release_entry(&e);
    fcntl_release_entry(pid, &e);
    if (strcmp(e.path, "/epoll") == 0)
      epoll_release(pid, i);
    else
      epoll_forget_fd(pid, i);
    if (e.f.tty == console_tty)
      continue;

    if (strcmp(e.path, "/pipe/read") == 0) {
      struct pipe_buf *pb = e.f.priv;
      if (pb)
        pb->read_refs--;
    }
    if (strcmp(e.path, "/pipe/write") == 0) {
      struct pipe_buf *pb = e.f.priv;
      if (pb) {
        pb->write_refs--;
        if (pb->write_refs == 0)
          pb->write_closed = 1;
      }
    }
    if (strcmp(e.path, "/eventfd") == 0) {
      struct eventfd_ctx *ctx = e.f.priv;
      if (ctx) {
        ctx->refs--;
        if (ctx->refs <= 0)
          kfree(ctx);
      }
      e.f.priv = NULL;
    }
#ifdef CONFIG_NET
    if (strncmp(e.path, "/net/tcp/", 9) == 0 && e.tcp_pcb >= 0) {
      extern void tcp_close(int);
      tcp_close(e.tcp_pcb);
    }
#endif
    vfs_close(&e.f);
  }
  fcntl_release_owner(pid);
}

static void fd_close_entry(int tgid, int fd, struct fdent *e) {
  flock_release_entry(e);
  fcntl_release_entry(tgid, e);
  if (strcmp(e->path, "/pipe/read") == 0 ||
      strcmp(e->path, "/pipe/write") == 0) {
    struct pipe_buf *pb = e->f.priv;
    if (pb) {
      if (strcmp(e->path, "/pipe/write") == 0) {
        pb->write_refs--;
        if (pb->write_refs == 0)
          pb->write_closed = 1;
      } else {
        pb->read_refs--;
      }
      pb->refs--;
      if (pb->refs == 0)
        kfree(pb);
      e->f.priv = NULL;
    }
  }
  if (strcmp(e->path, "/eventfd") == 0) {
    struct eventfd_ctx *ctx = e->f.priv;
    if (ctx) {
      ctx->refs--;
      if (ctx->refs <= 0)
        kfree(ctx);
    }
    e->f.priv = NULL;
  }
#ifdef CONFIG_NET
  if (strncmp(e->path, "/net/tcp/", 9) == 0 && e->tcp_pcb >= 0) {
    extern void tcp_close(int);
    tcp_close(e->tcp_pcb);
  }
#endif
  if (strcmp(e->path, "/epoll") == 0)
    epoll_release(tgid, fd);
  else
    epoll_forget_fd(tgid, fd);
  vfs_close(&e->f);
}

int64_t sys_closefd(int fd) {
  if (fd < 3)
    return 0;
  if (fd >= MAXFD)
    return -EBADF;
  int tgid = fd_tgid();
  uint64_t flags;
  struct fdent e;
  spin_lock_irqsave(fd_lock_of(tgid), &flags);
  if (!fdtables[tgid][fd].used) {
    spin_unlock_irqrestore(fd_lock_of(tgid), flags);
    return -EBADF;
  }
  e = fdtables[tgid][fd];
  memset(&fdtables[tgid][fd], 0, sizeof(struct fdent));
  spin_unlock_irqrestore(fd_lock_of(tgid), flags);
  fd_close_entry(tgid, fd, &e);
  return 0;
}

void close_cloexec_fds(int pid) {
  if (pid < 0 || pid >= MAX_PROCS)
    return;
  for (;;) {
    int fd = -1;
    uint64_t flags;
    struct fdent e;
    spin_lock_irqsave(fd_lock_of(pid), &flags);
    for (int i = 3; i < MAXFD; i++) {
      if (fdtables[pid][i].used && (fdtables[pid][i].flags & O_CLOEXEC)) {
        fd = i;
        e = fdtables[pid][i];
        memset(&fdtables[pid][i], 0, sizeof(struct fdent));
        break;
      }
    }
    spin_unlock_irqrestore(fd_lock_of(pid), flags);
    if (fd < 0)
      return;
    fd_close_entry(pid, fd, &e);
  }
}
static int64_t sys_lseekfd(int fd, long o, int w) {
  if (fd < 3 || fd >= MAXFD)
    return -EBADF;
  int pid = fd_tgid();
  uint64_t flags;
  spin_lock_irqsave(fd_lock_of(pid), &flags);
  if (!fdtables[pid][fd].used) {
    spin_unlock_irqrestore(fd_lock_of(pid), flags);
    return -EBADF;
  }
  struct fs_file *f = &fdtables[pid][fd].f;
  if (w == 0)
    f->pos = o;
  else if (w == 1)
    f->pos += o;
  else
    f->pos = f->size + o;
  int64_t ret = f->pos;
  spin_unlock_irqrestore(fd_lock_of(pid), flags);
  return ret;
}
static uint64_t stat_dev(uint32_t major, uint32_t minor) {
  return ((uint64_t)(minor & 0xff)) | ((uint64_t)major << 8) |
         ((uint64_t)(minor & ~0xffu) << 12);
}

static int64_t sys_fstatfd(int fd, void *st) {
  if (!access_ok(st, 144))
    return -EFAULT;

  if (fd >= 0 && fd < 3) {
    uint8_t k_st[144];
    memset(k_st, 0, 144);
    uint8_t *u = k_st;
    uint32_t mode = 0020666;
    memcpy(u + 24, &mode, 4);
    uint64_t sz = 0;
    memcpy(u + 48, &sz, 8);
    uint64_t blksize = 4096;
    memcpy(u + 56, &blksize, 8);
    uint64_t blk = 0;
    memcpy(u + 64, &blk, 8);
    for (int i = 0; i < 144; i++)
      ((uint8_t *)st)[i] = k_st[i];
    return 0;
  }

  if (fd < 0 || fd >= MAXFD)
    return -EBADF;
  int pid = fd_tgid();
  uint64_t flags;
  spin_lock_irqsave(fd_lock_of(pid), &flags);
  if (!fdtables[pid][fd].used) {
    spin_unlock_irqrestore(fd_lock_of(pid), flags);
    return -EBADF;
  }
  uint32_t mode = fdtables[pid][fd].f.mode;
  uint64_t sz = fdtables[pid][fd].f.size;
  uint64_t nl = fdtables[pid][fd].f.nlink ? fdtables[pid][fd].f.nlink : 1;
  uint64_t ino = fdtables[pid][fd].f.ino;
  uint64_t dev = stat_dev(fdtables[pid][fd].f.dev_major,
                          fdtables[pid][fd].f.dev_minor);
  uint64_t rdev = stat_dev(fdtables[pid][fd].f.rdev_major,
                           fdtables[pid][fd].f.rdev_minor);
  spin_unlock_irqrestore(fd_lock_of(pid), flags);
  if (mode == 0)
    mode = 0100644;

  uint8_t k_st[144];
  memset(k_st, 0, 144);
  uint8_t *u = k_st;

  memcpy(u + 0, &dev, 8);
  memcpy(u + 8, &ino, 8);
  memcpy(u + 24, &mode, 4);
  memcpy(u + 40, &rdev, 8);
  memcpy(u + 48, &sz, 8);
  uint64_t blksize = 4096;
  memcpy(u + 56, &blksize, 8);
  uint64_t blk = (sz + 511) / 512;
  memcpy(u + 64, &blk, 8);
  memcpy(u + 16, &nl, 8);

  for (int i = 0; i < 144; i++)
    ((uint8_t *)st)[i] = k_st[i];
  return 0;
}

static int64_t write_statfs_user(void *buf, const struct kstatfs *ks) {
  if (!buf || !access_ok(buf, 120))
    return -EFAULT;
  uint8_t k[120];
  memset(k, 0, sizeof(k));
  memcpy(k + 0, &ks->type, 8);
  memcpy(k + 8, &ks->bsize, 8);
  memcpy(k + 16, &ks->blocks, 8);
  memcpy(k + 24, &ks->bfree, 8);
  memcpy(k + 32, &ks->bavail, 8);
  memcpy(k + 40, &ks->files, 8);
  memcpy(k + 48, &ks->ffree, 8);
  memcpy(k + 56, &ks->fsid, 8);
  memcpy(k + 64, &ks->namelen, 8);
  memcpy(k + 72, &ks->frsize, 8);
  memcpy(k + 80, &ks->flags, 8);
  for (int i = 0; i < 120; i++)
    ((uint8_t *)buf)[i] = k[i];
  return 0;
}

static int64_t sys_statfs(const char *path, void *buf) {
  if (!buf || !access_ok(buf, 120))
    return -EFAULT;
  char abs_path[256];
  int64_t rr = resolve_user_at(AT_FDCWD, path, VFS_FOLLOW, abs_path,
                               sizeof(abs_path));
  if (rr)
    return rr;
  struct kstatfs ks;
  int r = vfs_statfs(abs_path, &ks);
  if (r)
    return r;
  return write_statfs_user(buf, &ks);
}

static int64_t sys_fstatfs(int fd, void *buf) {
  if (!buf || !access_ok(buf, 120))
    return -EFAULT;
  if (fd < 0 || fd >= MAXFD)
    return -EBADF;
  int pid = fd_tgid();
  uint64_t flags;
  spin_lock_irqsave(fd_lock_of(pid), &flags);
  if (!fdtables[pid][fd].used) {
    spin_unlock_irqrestore(fd_lock_of(pid), flags);
    return -EBADF;
  }
  struct fs_file f = fdtables[pid][fd].f;
  spin_unlock_irqrestore(fd_lock_of(pid), flags);
  struct kstatfs ks;
  int r = vfs_fstatfs(&f, &ks);
  if (r)
    return r;
  return write_statfs_user(buf, &ks);
}

static int64_t sys_writevfd(int fd, const struct iovec *iov, int c) {
  int64_t t = 0;
  for (int i = 0; i < c; i++)
    t += sys_writefd(fd, iov[i].iov_base, iov[i].iov_len);
  return t;
}

static inline void inc_priv_refs(struct fs_file *f) {
  if (f->priv) {
    if ((uint64_t)f->priv > 0x10000) {
      int *refs = (int *)f->priv;
      (*refs)++;
    }
  }
}

static void fd_inc_refs(struct fdent *e) {
  inc_priv_refs(&e->f);
  if (e->flock)
    flock_get_ref(e->flock);
  if (strcmp(e->path, "/pipe/read") == 0) {
    struct pipe_buf *pb = e->f.priv;
    if (pb)
      pb->read_refs++;
  } else if (strcmp(e->path, "/pipe/write") == 0) {
    struct pipe_buf *pb = e->f.priv;
    if (pb)
      pb->write_refs++;
  }
}

static int64_t dup_fd_locked(int oldfd, int cloexec, int minfd) {
  if (oldfd < 0 || oldfd >= MAXFD || !fdtable[oldfd].used)
    return -EBADF;
  int i = fd_alloc_from_locked(minfd);
  if (i < 0)
    return i;
  fdtable[i] = fdtable[oldfd];
  fd_inc_refs(&fdtable[i]);
  if (cloexec)
    fdtable[i].flags |= O_CLOEXEC;
  else
    fdtable[i].flags &= ~O_CLOEXEC;
  return i;
}

static int64_t sys_dupfd(int oldfd) {
  int pid = fd_tgid();
  uint64_t flags;
  spin_lock_irqsave(fd_lock_of(pid), &flags);
  int64_t ret = dup_fd_locked(oldfd, 0, 3);
  spin_unlock_irqrestore(fd_lock_of(pid), flags);
  return ret;
}

static int64_t sys_fcntl(int fd, int cmd, uint64_t arg) {
  int pid = fd_tgid();
  if (fd < 0 || fd >= MAXFD)
    return -EBADF;
  uint64_t flags;
  spin_lock_irqsave(fd_lock_of(pid), &flags);
  if (!fdtable[fd].used) {
    spin_unlock_irqrestore(fd_lock_of(pid), flags);
    return -EBADF;
  }
  if (cmd == F_GETLK || cmd == F_SETLK || cmd == F_SETLKW) {
    struct fcntl_fdinfo info;
    info.flags = fdtable[fd].flags;
    info.pos = fdtable[fd].f.pos;
    info.size = fdtable[fd].f.size;
    fcntl_key_init(&info.key, &fdtable[fd]);
    spin_unlock_irqrestore(fd_lock_of(pid), flags);
    return fcntl_lock_cmd(pid, &info, cmd, (void *)arg);
  }

  int64_t ret;
  switch (cmd) {
  case F_DUPFD:
  case F_DUPFD_CLOEXEC: {
    int64_t minfd = (int64_t)arg;
    if (minfd < 0 || minfd >= MAXFD) {
      ret = -EINVAL;
      break;
    }
    ret = dup_fd_locked(fd, cmd == F_DUPFD_CLOEXEC, (int)minfd);
    break;
  }
  case F_GETFD:
    ret = (fdtable[fd].flags & O_CLOEXEC) ? FD_CLOEXEC : 0;
    break;
  case F_SETFD:
    if (arg & FD_CLOEXEC)
      fdtable[fd].flags |= O_CLOEXEC;
    else
      fdtable[fd].flags &= ~O_CLOEXEC;
    ret = 0;
    break;
  case F_GETFL:
    ret = fdtable[fd].flags & (3 | O_APPEND | O_NONBLOCK);
    break;
  case F_SETFL: {
    uint64_t allowed = O_NONBLOCK | O_APPEND;
    fdtable[fd].flags = (fdtable[fd].flags & ~allowed) | (arg & allowed);
    ret = 0;
    break;
  }
  default:
    ret = -EINVAL;
    break;
  }
  spin_unlock_irqrestore(fd_lock_of(pid), flags);
  return ret;
}

static int64_t sys_mount(const char *source, const char *target,
                         const char *fstype) {
    (void)fstype;
    if (!source || !target) return -EFAULT;

    const char *dev_name = source;
    if (strncmp(source, "/dev/", 5) == 0) {
        dev_name = source + 5;
    } else if (strncmp(source, "/dev", 4) == 0) {
        dev_name = source + 4;
    }
    struct blkdev *dev = blkdev_by_name(dev_name);
    if (!dev)
        return -ENODEV;

    extern int fs_try_mount(struct blkdev *d, struct fs_ops **out_ops, void **out_sb);
    struct fs_ops *ops = NULL;
    void *sb = NULL;

    if (fs_try_mount(dev, &ops, &sb) != 0) {
        return -EINVAL;
    }

    return vfs_mount_at(target, ops, sb);
}
static int64_t sys_umount(const char *target) { return vfs_umount(target); }

static int64_t sys_unlinkat(int dfd, const char *path, int flags) {
  char abs_path[256];
  int64_t rr = resolve_user_at(dfd, path, 0, abs_path, sizeof(abs_path));
  if (rr)
    return rr;
  if (flags & AT_REMOVEDIR)
    return vfs_rmdir(abs_path);
  return vfs_unlink(abs_path);
}

static int64_t sys_unlink(const char *path) {
  return sys_unlinkat(AT_FDCWD, path, 0);
}

static int64_t sys_mkdirat(int dfd, const char *path, uint32_t mode) {
  char abs_path[256];
  int64_t rr = resolve_user_at(dfd, path, VFS_ALLOW_MISSING, abs_path,
                               sizeof(abs_path));
  if (rr)
    return rr;
  return vfs_mkdir(abs_path, mode);
}

static int64_t sys_mkdir(const char *path, uint32_t mode) {
  return sys_mkdirat(AT_FDCWD, path, mode);
}

static int64_t sys_rmdir(const char *path) {
  char abs_path[256];
  int64_t rr = resolve_user_at(AT_FDCWD, path, 0, abs_path,
                               sizeof(abs_path));
  if (rr)
    return rr;
  return vfs_rmdir(abs_path);
}

static int64_t stat_path_at(int dfd, const char *p, int follow, void *st) {
  if (!access_ok(st, 144))
    return -EFAULT;
  char abs_path[256];
  int64_t rr = resolve_user_at(dfd, p, follow ? VFS_FOLLOW : 0, abs_path,
                               sizeof(abs_path));
  if (rr)
    return rr;

  struct fs_file f;
  int or = vfs_open_resolved(abs_path, &f);
  if (or != 0)
    return or;

  uint8_t k_st[144];
  memset(k_st, 0, 144);
  uint8_t *u = k_st;

  uint64_t dev = stat_dev(f.dev_major, f.dev_minor);
  memcpy(u + 0, &dev, 8);
  memcpy(u + 8, &f.ino, 8);

  uint32_t mode = f.mode;
  if (mode == 0) {
    mode = (f.size == 0 && f.priv == NULL) ? 0040755 : 0100644;
  }
  memcpy(u + 24, &mode, 4);

  uint64_t rdev = stat_dev(f.rdev_major, f.rdev_minor);
  memcpy(u + 40, &rdev, 8);

  uint64_t sz = f.size;
  if ((mode & 0170000) == 0040000)
    sz = 4096;
  memcpy(u + 48, &sz, 8);

  uint64_t blksize = 4096;
  memcpy(u + 56, &blksize, 8);
  uint64_t blk = (sz + 511) / 512;
  memcpy(u + 64, &blk, 8);

  uint32_t zero = 0;
  memcpy(u + 28, &zero, 4);
  memcpy(u + 32, &zero, 4);

  uint64_t nl = f.nlink ? f.nlink : 1;
  memcpy(u + 16, &nl, 8);

  vfs_close(&f);

  for (int i = 0; i < 144; i++) {
    ((uint8_t *)st)[i] = k_st[i];
  }
  return 0;
}

static int64_t sys_statx(int dfd, const char *path, int flags,
                         unsigned int mask, struct statx *stx) {
  if (!access_ok(stx, sizeof(struct statx)))
    return -EFAULT;
  (void)mask;

  char abs_path[256];
  int follow = !(flags & AT_SYMLINK_NOFOLLOW);
  int64_t rr = resolve_user_at(dfd, path, follow ? VFS_FOLLOW : 0,
                               abs_path, sizeof(abs_path));
  if (rr)
    return rr;
  struct fs_file f;
  int or = vfs_open_resolved(abs_path, &f);
  if (or != 0)
    return or;

  struct statx k_stx;
  memset(&k_stx, 0, sizeof(k_stx));

  k_stx.stx_mask = 0x7ff | 0x400;
  k_stx.stx_blksize = 4096;
  k_stx.stx_nlink = f.nlink ? f.nlink : 1;
  k_stx.stx_uid = f.uid;
  k_stx.stx_gid = f.gid;
  k_stx.stx_ino = f.ino;
  k_stx.stx_dev_major = f.dev_major;
  k_stx.stx_dev_minor = f.dev_minor;
  uint64_t sz = f.size;
  if ((f.mode & 0170000) == 0040000)
    sz = 4096;
  k_stx.stx_size = sz;
  k_stx.stx_blocks = (sz + 511) / 512;
  k_stx.stx_rdev_major = f.rdev_major;
  k_stx.stx_rdev_minor = f.rdev_minor;

  uint32_t mode = f.mode;
  if (mode == 0)
    mode = 0100644;
  k_stx.stx_mode = (uint16_t)mode;

  vfs_close(&f);
  uint8_t *src = (uint8_t *)&k_stx;
  uint8_t *dst = (uint8_t *)stx;
  for (size_t i = 0; i < sizeof(struct statx); i++) {
    dst[i] = src[i];
  }

  return 0;
}

static int64_t sys_faccessat(int dfd, const char *p, int m, int flags);
static int64_t sys_access(const char *p, int m) {
  return sys_faccessat(AT_FDCWD, p, m, 0);
}

static int64_t sys_faccessat(int dfd, const char *p, int m, int flags) {
  char abs_path[256];
  int follow = !(flags & AT_SYMLINK_NOFOLLOW);
  int64_t rr = resolve_user_at(dfd, p, follow ? VFS_FOLLOW : 0, abs_path,
                               sizeof(abs_path));
  if (rr)
    return rr;

  if (strcmp(abs_path, "/dev/urandom") == 0 ||
      strcmp(abs_path, "/dev/random") == 0) {
    return 0;
  }

  struct fs_file f;
  int or = vfs_open_resolved(abs_path, &f);
  if (or != 0)
    return or;
  int ok = (m == 0) || vfs_check_perm(&f, m);
  vfs_close(&f);
  return ok ? 0 : -EACCES;
}

struct file_vma {
  int used;
  int pid;
  uint64_t start;
  uint64_t length;
  int fd;
  uint64_t file_offset;
  int prot;
};
#define MAX_VMAS 1024
static struct file_vma vmas[MAX_VMAS];

static uint64_t user_brk_base[MAX_PROCS];
static uint64_t user_brk_cur[MAX_PROCS];
static uint64_t user_mmap_base[MAX_PROCS];
static spinlock_t mmap_locks[MAX_PROCS] __attribute__((aligned(64)));
static int mmap_locks_ready;

static void mmap_locks_init(void) {
  if (__atomic_load_n(&mmap_locks_ready, __ATOMIC_ACQUIRE))
    return;
  for (int i = 0; i < MAX_PROCS; i++)
    spinlock_init(&mmap_locks[i]);
  __atomic_store_n(&mmap_locks_ready, 1, __ATOMIC_RELEASE);
}

static inline spinlock_t *mmap_lock_of(int pid) {
  if (pid < 0 || pid >= MAX_PROCS)
    pid = 0;
  return &mmap_locks[pid];
}

static void munmap_page(uint64_t cr3, uint64_t a);

static int64_t sys_brk(uint64_t a) {
  int pid = current ? current->tgid : 0;
  if (pid >= MAX_PROCS)
    return -ENOMEM;
  uint64_t fl, cur, base;
  spin_lock_irqsave(mmap_lock_of(pid), &fl);
  if (!user_brk_cur[pid]) {
    user_brk_base[pid] = 0x0000100000000000ULL;
    user_brk_cur[pid] = 0x0000100000000000ULL;
  }
  cur = user_brk_cur[pid];
  base = user_brk_base[pid];
  spin_unlock_irqrestore(mmap_lock_of(pid), fl);
  if (a == 0)
    return cur;
  if (a >= base) {
    while (cur < a) {
      uint64_t pg = pmm_alloc();
      if (!pg)
        break;
      if (vm_map_chk((uint64_t *)current->cr3, cur, pg, 0x07) < 0) {
        pmm_free(pg);
        break;
      }
      memset(phys_to_virt(pg), 0, 4096);
      cur += 4096;
      spin_lock_irqsave(mmap_lock_of(pid), &fl);
      user_brk_cur[pid] = cur;
      spin_unlock_irqrestore(mmap_lock_of(pid), fl);
    }
    uint64_t want = (a + 4095) & ~4095ULL;
    while (cur > want) {
      cur -= 4096;
      spin_lock_irqsave(mmap_lock_of(pid), &fl);
      user_brk_cur[pid] = cur;
      spin_unlock_irqrestore(mmap_lock_of(pid), fl);
      munmap_page(current->cr3, cur);
    }
  }
  return cur;
}

void reset_mm_state(int pid) {
  if (pid >= 0 && pid < MAX_PROCS) {
    uint64_t fl;
    spin_lock_irqsave(mmap_lock_of(pid), &fl);
    for (int i = 0; i < MAX_VMAS; i++) {
      if (vmas[i].used && vmas[i].pid == pid)
        vmas[i].used = 0;
    }
    user_brk_base[pid] = 0;
    user_brk_cur[pid] = 0;
    user_mmap_base[pid] = 0;
    spin_unlock_irqrestore(mmap_lock_of(pid), fl);
  }
}

static uint8_t *mmap_arena;
__attribute__((unused)) static size_t mmap_off = 0;
__attribute__((unused)) static void mmap_arena_get(void) {
  if (mmap_arena)
    return;
  uint64_t b = pmm_alloc_contig_top(4194304 / 4096, 0x4000000ULL, 0x40000000ULL);
  if (!b)
    return;
  mmap_arena = (uint8_t *)phys_to_virt(b);
  memset(mmap_arena, 0, 4194304);
}


void proc_reap_cleanup(int pid) {
  if (pid < 0 || pid >= MAX_PROCS)
    return;
  cleanup_process_fds(pid);
  reset_mm_state(pid);
  copy_str(cwd_table[pid], "/", 256);
}

int handle_file_page_fault(uint64_t addr, uint64_t err_code) {
  if (err_code & 0x1)
    return 0;

  uint64_t page_addr = addr & ~0xFFF;
  int pid = current ? current->tgid : 0;

  struct file_vma v;
  int found = 0;
  uint64_t fl;
  spin_lock_irqsave(mmap_lock_of(pid), &fl);
  for (int i = 0; i < MAX_VMAS; i++) {
    if (vmas[i].used && vmas[i].pid == pid && page_addr >= vmas[i].start &&
        page_addr < (vmas[i].start + vmas[i].length)) {
      v = vmas[i];
      found = 1;
      break;
    }
  }
  spin_unlock_irqrestore(mmap_lock_of(pid), fl);
  if (!found)
    return 0;

  uint64_t phys_page = pmm_alloc();
  if (!phys_page)
    return 0;
  memset(phys_to_virt(phys_page), 0, 4096);

  uint64_t offset_in_vma = page_addr - v.start;
  uint64_t file_offset = v.file_offset + offset_in_vma;

  int fd = v.fd;
  uint64_t fdflags;
  spin_lock_irqsave(fd_lock_of(pid), &fdflags);
  if (fd >= 0 && fd < MAXFD && fdtables[pid][fd].used) {
    struct fs_file *f = &fdtables[pid][fd].f;
    size_t old_pos = f->pos;

    f->pos = file_offset;
    size_t to_read = 4096;
    if (file_offset + to_read > f->size) {
      to_read = f->size - file_offset;
    }

    if (to_read > 0) {
      vfs_read(f, phys_to_virt(phys_page), to_read);
    }
    f->pos = old_pos;
  }
  spin_unlock_irqrestore(fd_lock_of(pid), fdflags);

  uint64_t flags = 0x05;
  if (v.prot & 0x2)
    flags |= 0x02;

  int mr = vm_map_if_absent((uint64_t *)current->cr3, page_addr, phys_page, flags);
  if (mr <= 0)
    pmm_free(phys_page);
  if (mr < 0)
    return 0;

  __asm__ volatile("invlpg (%0)" ::"r"(page_addr) : "memory");

  return 1;
}

static int64_t sys_mmap(uint64_t a, size_t len, int p, int f, int fd,
                        int64_t o) {
  int pid = current ? current->tgid : 0;
  if (pid >= MAX_PROCS)
    return -ENOMEM;
  if (len == 0)
    return -EINVAL;

  len = (len + 4095) & ~4095UL;

  int is_file = 0;
  if (fd >= 3 && fd < MAXFD) {
    uint64_t fdfl;
    spin_lock_irqsave(fd_lock_of(pid), &fdfl);
    is_file = fdtables[pid][fd].used;
    spin_unlock_irqrestore(fd_lock_of(pid), fdfl);
  }
  int fixed = (f & 0x10) && a;
  uint64_t fl;
  uint64_t va;

  if (is_file) {
    spin_lock_irqsave(mmap_lock_of(pid), &fl);
    if (!user_mmap_base[pid])
      user_mmap_base[pid] = 0x0000600000000000ULL;
    if (fixed) {
      va = a & ~0xFFFULL;
    } else {
      va = user_mmap_base[pid];
      if (va >= 0x0000700000000000ULL) {
        user_mmap_base[pid] = 0x0000600000000000ULL;
        va = user_mmap_base[pid];
      }
    }
    int vma_idx = -1;
    for (int i = 0; i < MAX_VMAS; i++) {
      if (!vmas[i].used) {
        vma_idx = i;
        break;
      }
    }
    if (vma_idx == -1) {
      spin_unlock_irqrestore(mmap_lock_of(pid), fl);
      return -ENOMEM;
    }
    vmas[vma_idx].pid = pid;
    vmas[vma_idx].start = va;
    vmas[vma_idx].length = len;
    vmas[vma_idx].fd = fd;
    vmas[vma_idx].file_offset = o;
    vmas[vma_idx].prot = p;
    vmas[vma_idx].used = 1;
    if (!fixed)
      user_mmap_base[pid] += len;
    spin_unlock_irqrestore(mmap_lock_of(pid), fl);

    if (fixed) {
      for (size_t u = 0; u < len; u += 4096)
        munmap_page(current->cr3, va + u);
    }

    uint64_t flags = 0x07;

    for (size_t off = 0; off < len; off += 4096) {
      uint64_t pg = pmm_alloc();
      if (!pg) break;
      memset(phys_to_virt(pg), 0, 4096);

      uint64_t file_off = o + off;
      uint64_t fdfl;
      spin_lock_irqsave(fd_lock_of(pid), &fdfl);
      if (!fdtables[pid][fd].used) {
        spin_unlock_irqrestore(fd_lock_of(pid), fdfl);
        pmm_free(pg);
        for (size_t u = 0; u < off; u += 4096)
          munmap_page(current->cr3, va + u);
        return -EBADF;
      }
      struct fs_file *mf = &fdtables[pid][fd].f;
      if (file_off < mf->size) {
        size_t old_pos = mf->pos;
        mf->pos = file_off;
        size_t to_read = 4096;
        if (file_off + to_read > mf->size)
          to_read = mf->size - file_off;
        if (to_read > 0)
          vfs_read(mf, phys_to_virt(pg), to_read);
        mf->pos = old_pos;
      }
      spin_unlock_irqrestore(fd_lock_of(pid), fdfl);

      if (vm_map_chk((uint64_t *)current->cr3, va + off, pg, flags) < 0) {
        pmm_free(pg);
        for (size_t u = 0; u < off; u += 4096)
          munmap_page(current->cr3, va + u);
        return -ENOMEM;
      }
    }

    return va;
  }

#ifdef CONFIG_VM
  if (current && current->cr3) {
    spin_lock_irqsave(mmap_lock_of(pid), &fl);
    if (!user_mmap_base[pid])
      user_mmap_base[pid] = 0x0000600000000000ULL;
    uint64_t va_anon = fixed ? a : user_mmap_base[pid];
    if (va_anon >= 0x0000700000000000ULL) {
      user_mmap_base[pid] = 0x0000600000000000ULL;
      va_anon = user_mmap_base[pid];
    }
    if (!fixed)
      user_mmap_base[pid] += len;
    spin_unlock_irqrestore(mmap_lock_of(pid), fl);
    for (size_t off = 0; off < len; off += 4096) {
      uint64_t fr = pmm_alloc();
      if (!fr || vm_map_chk((uint64_t *)current->cr3, va_anon + off, fr, 0x07) < 0) {
        if (fr)
          pmm_free(fr);
        for (size_t u = 0; u < off; u += 4096)
          munmap_page(current->cr3, va_anon + u);
        return -ENOMEM;
      }
      memset(phys_to_virt(fr), 0, 4096);
    }
    return va_anon;
  }
#endif
  return -ENOMEM;
}

static int64_t sys_pipe(int pipefd[2]) {
  struct pipe_buf *pb = kmalloc(sizeof(struct pipe_buf));
  if (!pb)
    return -ENOMEM;
  memset(pb, 0, sizeof(*pb));
  pb->refs = 2;
  pb->write_closed = 0;
  pb->read_refs = 1;
  pb->write_refs = 1;
  int pid = fd_tgid();
  uint64_t flags;
  spin_lock_irqsave(fd_lock_of(pid), &flags);
  int rfd = fd_alloc_locked();
  if (rfd < 0) {
    spin_unlock_irqrestore(fd_lock_of(pid), flags);
    kfree(pb);
    return -EMFILE;
  }
  int wfd = fd_alloc_locked();
  if (wfd < 0) {
    memset(&fdtables[pid][rfd], 0, sizeof(struct fdent));
    spin_unlock_irqrestore(fd_lock_of(pid), flags);
    kfree(pb);
    return -EMFILE;
  }
  memset(&fdtables[pid][rfd], 0, sizeof(struct fdent));
  fdtables[pid][rfd].used = 1;
  fdtables[pid][rfd].f.priv = pb;
  fdtables[pid][rfd].f.mode = 0020666;
  copy_str(fdtables[pid][rfd].path, "/pipe/read", 128);
  memset(&fdtables[pid][wfd], 0, sizeof(struct fdent));
  fdtables[pid][wfd].used = 1;
  fdtables[pid][wfd].f.priv = pb;
  fdtables[pid][wfd].f.mode = 0020666;
  copy_str(fdtables[pid][wfd].path, "/pipe/write", 128);
  spin_unlock_irqrestore(fd_lock_of(pid), flags);
  pipefd[0] = rfd;
  pipefd[1] = wfd;
  return 0;
}

static void munmap_page(uint64_t cr3, uint64_t a) {
    vm_unmap_page(cr3, a);
}

static int64_t sys_munmap(uint64_t addr, size_t length) {
    if (addr & 0xFFF) return -EINVAL;
    if (length == 0) return -EINVAL;
    length = (length + 0xFFF) & ~0xFFF;

    uint64_t cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    cr3 &= ~0xFFF;

    for (uint64_t a = addr; a < addr + length; a += 0x1000)
        munmap_page(cr3, a);
    return 0;
}

static int64_t sys_mprotect(uint64_t addr, size_t len, int prot) {
  if (!current || !current->cr3) return -EINVAL;
  if (addr & 0xFFF) return -EINVAL;
  if (len == 0) return 0;
  len = (len + 0xFFF) & ~0xFFFULL;
  if (addr >= 0x0000800000000000ULL || addr + len > 0x0000800000000000ULL) {
    return -ENOMEM;
  }
  int pid = current ? current->tgid : 0;
  uint64_t fl;
  spin_lock_irqsave(mmap_lock_of(pid), &fl);
  for (int i = 0; i < MAX_VMAS; i++) {
    if (vmas[i].used && vmas[i].pid == pid) {
      if (addr < vmas[i].start + vmas[i].length && (addr + len) > vmas[i].start) {
        vmas[i].prot = prot;
      }
    }
  }
  spin_unlock_irqrestore(mmap_lock_of(pid), fl);
  uint64_t end = addr + len;
  for (uint64_t curr = addr; curr < end; curr += 4096)
    vm_protect_page(current->cr3, curr, prot);
  return 0;
}

static uint64_t now_ns(void) {
  extern uint64_t tsc_hz, boot_tsc;
  if (tsc_hz) {
    uint64_t t = rdtsc();
    if (t >= boot_tsc) {
      uint64_t d = t - boot_tsc;
      uint64_t s = d / tsc_hz;
      uint64_t r = d % tsc_hz;
      return s * 1000000000ULL + (r * 1000000000ULL) / tsc_hz;
    }
  }
#ifdef CONFIG_SCHED_HZ
  return timer_ticks * (1000000000ULL / CONFIG_SCHED_HZ);
#else
  return timer_ticks * 10000000ULL;
#endif
}

uint64_t clock_monotonic_ns(void) { return now_ns(); }

static uint64_t realtime_offset_ns;
static int realtime_ready;

void clock_init(void) {
  uint64_t unix_sec = rtc_read_unix();
  uint64_t mono_ns = now_ns();
  if (unix_sec && unix_sec <= 18446744073ULL &&
      unix_sec * 1000000000ULL >= mono_ns) {
    realtime_offset_ns = unix_sec * 1000000000ULL - mono_ns;
    realtime_ready = 1;
  } else {
    realtime_offset_ns = 0;
    realtime_ready = 0;
  }
}

static uint64_t realtime_ns(void) {
  if (!realtime_ready)
    clock_init();
  return realtime_offset_ns + now_ns();
}

uint64_t clock_realtime_ns(void) { return realtime_ns(); }

static int64_t sys_gettimeofday(struct timeval *tv, void *tz) {
  (void)tz;
  if (tv) {
    if (!access_ok(tv, sizeof(struct timeval)))
      return -EFAULT;
    uint64_t ns = realtime_ns();
    tv->tv_sec = ns / 1000000000ULL;
    tv->tv_usec = (ns % 1000000000ULL) / 1000ULL;
  }
  return 0;
}
static int64_t sys_clock_gettime(int c, struct timespec *ts) {
  if (ts) {
    if (!access_ok(ts, sizeof(struct timespec)))
      return -EFAULT;
  }
  uint64_t ns;
  switch (c) {
  case CLOCK_REALTIME:
  case CLOCK_REALTIME_COARSE:
    ns = realtime_ns();
    break;
  case CLOCK_MONOTONIC:
  case CLOCK_MONOTONIC_RAW:
  case CLOCK_MONOTONIC_COARSE:
  case CLOCK_BOOTTIME:
    ns = now_ns();
    break;
  default:
    return -EINVAL;
  }
  if (ts) {
    ts->tv_sec = ns / 1000000000ULL;
    ts->tv_nsec = ns % 1000000000ULL;
  }
  return 0;
}

static int64_t sys_nanosleep(const struct timespec *req, struct timespec *rem) {
  if (!req || !access_ok(req, sizeof(struct timespec))) {
    return -EFAULT;
  }
  uint64_t ns = req->tv_sec * 1000000000ULL + req->tv_nsec;
  uint64_t ticks = (ns + 9999999) / 10000000;
  if (ticks == 0) ticks = 1;
  current->sleep_until = timer_ticks + ticks;
  current->state = T_BLOCKED;
  yield();
  if (current->sleep_until != 0 && timer_ticks < current->sleep_until) {
    uint64_t left_ns = (current->sleep_until - timer_ticks) * 10000000ULL;
    current->sleep_until = 0;
    if (rem && access_ok(rem, sizeof(struct timespec))) {
      rem->tv_sec = left_ns / 1000000000ULL;
      rem->tv_nsec = left_ns % 1000000000ULL;
    }
    return -EINTR;
  }
  current->sleep_until = 0;
  return 0;
}

static int64_t sys_utimensat(int dfd, const char *path, const void *times,
                             int flags) {
  (void)dfd;
  (void)path;
  (void)times;
  (void)flags;
  return 0;
}

static int64_t sys_utimes(const char *path, const void *times) {
  (void)path;
  (void)times;
  return 0;
}
static int64_t sys_uname(struct utsname *u) {
  if (!u || !access_ok(u, sizeof(struct utsname)))
    return -EFAULT;
  copy_str(u->sysname, "Copper", 65);
  copy_str(u->nodename, "copper", 65);
  copy_str(u->release, "0.2.0", 65);
  copy_str(u->version, "#1 SMP Copper", 65);
  copy_str(u->machine, "x86_64", 65);
  copy_str(u->domainname, "(none)", 65);
  return 0;
}
static int64_t sys_readlinkat(int dfd, const char *p, char *b, size_t s) {
  if (!access_ok(b, s))
    return -EFAULT;
  char abs_path[256];
  int64_t rr = resolve_user_at(dfd, p, 0, abs_path, sizeof(abs_path));
  if (rr)
    return rr;
  int ret = vfs_readlink(abs_path, b, s);
  if (ret < 0)
    return ret;
  return ret;
}

static int64_t sys_readlink(const char *p, char *b, size_t s) {
  return sys_readlinkat(AT_FDCWD, p, b, s);
}

static int64_t sys_symlinkat(const char *target, int dfd, const char *linkpath) {
  char tgt[4096];
  int tr = copy_user_string(target, tgt, sizeof(tgt));
  if (tr)
    return tr;
  char abs_path[256];
  int64_t rr = resolve_user_at(dfd, linkpath, VFS_ALLOW_MISSING, abs_path,
                               sizeof(abs_path));
  if (rr)
    return rr;
  return vfs_symlink(abs_path, tgt);
}

static int64_t sys_symlink(const char *target, const char *linkpath) {
  return sys_symlinkat(target, AT_FDCWD, linkpath);
}

static int64_t sys_linkat(int olddfd, const char *oldpath, int newdfd,
                          const char *newpath, int flags) {
  if (flags & ~AT_SYMLINK_FOLLOW)
    return -EINVAL;
  char old_abs[256], new_abs[256];
  int oflags = (flags & AT_SYMLINK_FOLLOW) ? VFS_FOLLOW : 0;
  int64_t rr = resolve_user_at(olddfd, oldpath, oflags, old_abs,
                               sizeof(old_abs));
  if (rr)
    return rr;
  rr = resolve_user_at(newdfd, newpath, VFS_ALLOW_MISSING, new_abs,
                       sizeof(new_abs));
  if (rr)
    return rr;
  return vfs_link(old_abs, new_abs);
}

static int64_t sys_link(const char *oldpath, const char *newpath) {
  return sys_linkat(AT_FDCWD, oldpath, AT_FDCWD, newpath, 0);
}
static int64_t sys_syslog(int type, char *buf, int len) {
  switch (type) {
  case 0:
  case 1:
    return 0;
  case 2:
    if (!buf || len < 0)
      return -EINVAL;
    if (!len)
      return 0;
    if (!access_ok(buf, (size_t)len))
      return -EFAULT;
    return klog_syslog_read(buf, (size_t)len);
  case 3:
    if (!buf || len < 0)
      return -EINVAL;
    if (!len)
      return 0;
    if (!access_ok(buf, (size_t)len))
      return -EFAULT;
    return klog_syslog_read_all(buf, (size_t)len, 0);
  case 4:
    if (!buf || len < 0)
      return -EINVAL;
    if (!len)
      return 0;
    if (!access_ok(buf, (size_t)len))
      return -EFAULT;
    return klog_syslog_read_all(buf, (size_t)len, 1);
  case 5:
    return klog_syslog_clear();
  case 6:
  case 7:
    return 0;
  case 8:
    if (len < 1 || len > 8)
      return -EINVAL;
    return 0;
  case 9:
    return klog_syslog_unread();
  case 10:
    return klog_syslog_size();
  default:
    return -EINVAL;
  }
}

static int64_t sys_getrandom(void *b, size_t n, unsigned f) {
  if (!access_ok(b, n))
    return -EFAULT;
  (void)f;
  uint8_t *x = b;
  uint64_t s = rdtsc();
  for (size_t i = 0; i < n; i++) {
    s = s * 6364136223846793005UL + 1442695040888963407UL;
    x[i] = (uint8_t)(s >> 33);
  }
  return n;
}

static int64_t sys_arch_prctl(int c, uint64_t a) {
  if (c == 0x1002) {
    current->fsbase = a;
    __asm__ volatile("wrmsr" ::"c"(0xC0000100), "a"((uint32_t)(a & 0xFFFFFFFF)),
                     "d"((uint32_t)(a >> 32)));
    return 0;
  }
  if (c == 0x1001)
    return 0;
  return 0;
}
static int64_t sys_exit_group(int c) {
  do_exit_group(c);
  return 0;
}

static int64_t sys_exit(int c) {
#ifdef CONFIG_DEBUG_SYSCALL
  con_puts("[exit] code=");
  put_u64((uint64_t)(int64_t)c);
  con_puts(" task=");
  con_puts(current ? current->name : "?");
  con_puts("\n");
#endif
#ifdef CONFIG_PROC_EXIT
  do_exit(c);
  return 0;
#else
  for (;;) {
    yield();
  }
#endif
}

struct linux_dirent64 {
  uint64_t d_ino;
  int64_t d_off;
  uint16_t d_reclen;
  uint8_t d_type;
  char d_name[];
};
static int64_t sys_getdents64(int fd, void *d, size_t count) {
  if (fd < 3 || fd >= MAXFD)
    return -EBADF;
  if (!access_ok(d, count))
    return -EFAULT;
  size_t out = 0;
  struct fs_dirent de;
  int pid = fd_tgid();
  while (out + 32 < count) {
    char path[128];
    int idx;
    uint64_t flags;
    spin_lock_irqsave(fd_lock_of(pid), &flags);
    if (!fdtables[pid][fd].used) {
      spin_unlock_irqrestore(fd_lock_of(pid), flags);
      return out ? (int64_t)out : -EBADF;
    }
    copy_str(path, fdtables[pid][fd].path, 128);
    idx = fdtables[pid][fd].dir_idx;
    spin_unlock_irqrestore(fd_lock_of(pid), flags);
    if (vfs_readdir(path, idx, &de))
      break;
    spin_lock_irqsave(fd_lock_of(pid), &flags);
    if (fdtables[pid][fd].used)
      fdtables[pid][fd].dir_idx = idx + 1;
    spin_unlock_irqrestore(fd_lock_of(pid), flags);
    size_t nl = strlen(de.name) + 1;
    size_t rec = (24 + nl + 7) & ~7UL;
    if (out + rec > count)
      break;
    struct linux_dirent64 *e = (struct linux_dirent64 *)((uint8_t *)d + out);
    e->d_ino = idx + 1;
    e->d_off = out + rec;
    e->d_reclen = rec;
    uint8_t d_type = 8;
    if (de.is_dir) d_type = 4;
    if (de.mode & 0120000) d_type = 10;
    e->d_type = d_type;
    memcpy(e->d_name, de.name, nl);
    out += rec;
  }
  return out;
}
static int64_t sys_pread(int fd, void *b, size_t n, int64_t o) {
  if (fd < 3 || fd >= MAXFD)
    return -EBADF;
  if (!access_ok(b, n))
    return -EFAULT;
  int pid = fd_tgid();
  uint64_t flags;
  spin_lock_irqsave(fd_lock_of(pid), &flags);
  if (!fdtables[pid][fd].used) {
    spin_unlock_irqrestore(fd_lock_of(pid), flags);
    return -EBADF;
  }
  size_t chunk = n > 65536 ? 65536 : n;
  void *tmp = kmalloc(chunk ? chunk : 1);
  if (!tmp) {
    spin_unlock_irqrestore(fd_lock_of(pid), flags);
    return -ENOMEM;
  }
  struct fs_file *f = &fdtables[pid][fd].f;
  size_t old = f->pos;
  f->pos = o;
  int64_t r = vfs_read(f, tmp, chunk);
  f->pos = old;
  spin_unlock_irqrestore(fd_lock_of(pid), flags);
  if (r > 0)
    memcpy(b, tmp, (size_t)r);
  kfree(tmp);
  return r;
}
static int64_t sys_pwrite(int fd, void *b, size_t n, int64_t o) {
  if (fd < 3 || fd >= MAXFD)
    return -EBADF;
  if (!access_ok(b, n))
    return -EFAULT;
  int pid = fd_tgid();
  uint64_t flags;
  spin_lock_irqsave(fd_lock_of(pid), &flags);
  if (!fdtables[pid][fd].used) {
    spin_unlock_irqrestore(fd_lock_of(pid), flags);
    return -EBADF;
  }
  size_t chunk = n > 65536 ? 65536 : n;
  void *tmp = kmalloc(chunk ? chunk : 1);
  if (!tmp) {
    spin_unlock_irqrestore(fd_lock_of(pid), flags);
    return -ENOMEM;
  }
  spin_unlock_irqrestore(fd_lock_of(pid), flags);
  memcpy(tmp, b, chunk);
  spin_lock_irqsave(fd_lock_of(pid), &flags);
  if (!fdtables[pid][fd].used) {
    spin_unlock_irqrestore(fd_lock_of(pid), flags);
    kfree(tmp);
    return -EBADF;
  }
  struct fs_file *f = &fdtables[pid][fd].f;
  size_t old = f->pos;
  f->pos = o;
  int64_t r = vfs_write(f, tmp, chunk);
  f->pos = old;
  spin_unlock_irqrestore(fd_lock_of(pid), flags);
  kfree(tmp);
  return r;
}

static int64_t sys_ftruncate(int fd, uint64_t length) {
    if (fd < 3 || fd >= MAXFD)
        return -EBADF;
    int pid = fd_tgid();
    uint64_t flags;
    spin_lock_irqsave(fd_lock_of(pid), &flags);
    if (!fdtables[pid][fd].used) {
        spin_unlock_irqrestore(fd_lock_of(pid), flags);
        return -EBADF;
    }
    int64_t ret = vfs_truncate(&fdtables[pid][fd].f, length);
    spin_unlock_irqrestore(fd_lock_of(pid), flags);
    return ret;
}
static int64_t sys_truncate(const char *path, uint64_t length) {
    char abs_path[256];
    int64_t rr = resolve_user_at(AT_FDCWD, path, VFS_FOLLOW, abs_path,
                                 sizeof(abs_path));
    if (rr)
        return rr;
    struct fs_file f;
    memset(&f, 0, sizeof(f));
    int or = vfs_open_resolved(abs_path, &f);
    if (or != 0)
        return or;
    int64_t r;
    if ((f.mode & 0170000) == 0040000)
        r = -EISDIR;
    else if (!f.ops || !f.ops->truncate)
        r = -EINVAL;
    else
        r = vfs_truncate(&f, length);
    vfs_close(&f);
    return r;
}
static int64_t sys_futex(struct pt_regs *r) {
  return futex_op((uint32_t *)r->rdi, (int)r->rsi, (uint32_t)r->rdx, r->r10,
                  (uint32_t *)r->r8, (uint32_t)r->r9);
}

struct fork_ctx {
  uint64_t rax;
  uint64_t rbx;
  uint64_t rcx;
  uint64_t rdx;
  uint64_t rsi;
  uint64_t rdi;
  uint64_t rbp;
  uint64_t r8;
  uint64_t r9;
  uint64_t r10;
  uint64_t r11;
  uint64_t r12;
  uint64_t r13;
  uint64_t r14;
  uint64_t r15;
  uint64_t rip;
  uint64_t rsp;
  uint64_t rflags;
  uint64_t cr3;
  uint64_t fsbase;
  uint64_t ctid;
  int set_tid;
  int clear_tid;
};

__attribute__((naked, unused)) static void fork_iretq( __attribute__((unused)) struct fork_ctx *ctx) {
  __asm__ volatile("mov %rdi, %r15 \n\t"
                   "mov 120(%r15), %r8 \n\t"
                   "mov 128(%r15), %r9 \n\t"
                   "mov 136(%r15), %r10 \n\t"

                   "mov $0x23, %rax \n\t"
                   "push %rax \n\t"
                   "push %r9 \n\t"
                   "push %r10 \n\t"
                   "mov $0x2b, %rax \n\t"
                   "push %rax \n\t"
                   "push %r8 \n\t"

                   "mov 8(%r15), %rbx \n\t"
                   "mov 16(%r15), %rcx \n\t"
                   "mov 24(%r15), %rdx \n\t"
                   "mov 32(%r15), %rsi \n\t"
                   "mov 40(%r15), %rdi \n\t"
                   "mov 48(%r15), %rbp \n\t"
                   "mov 56(%r15), %r8 \n\t"
                   "mov 64(%r15), %r9 \n\t"
                   "mov 72(%r15), %r10 \n\t"
                   "mov 80(%r15), %r11 \n\t"
                   "mov 88(%r15), %r12 \n\t"
                   "mov 96(%r15), %r13 \n\t"
                   "mov 104(%r15), %r14 \n\t"
                   "mov 112(%r15), %r15 \n\t"

                   "xor %rax, %rax \n\t"
                   "cld \n\t"
                   "sti \n\t"
                   "iretq \n\t");
}

static void fork_trampoline(void *arg) {
  struct fork_ctx ctx = *(struct fork_ctx *)arg;
  kfree(arg);
  current->cr3 = ctx.cr3;
  current->fsbase = ctx.fsbase;
  percpu_set_active_cr3(ctx.cr3 & ~0xFFFULL);
  __asm__ volatile("mov %0, %%cr3" ::"r"(ctx.cr3) : "memory");
  __asm__ volatile("wrmsr" ::"c"(0xC0000100),
                   "a"((uint32_t)(ctx.fsbase & 0xFFFFFFFF)),
                   "d"((uint32_t)(ctx.fsbase >> 32))
                   : "memory");
  if (ctx.set_tid || ctx.clear_tid)
    proc_thread_started(ctx.ctid, ctx.set_tid, ctx.clear_tid);
  fork_iretq(&ctx);
  __builtin_unreachable();
}

static int64_t do_clone(struct pt_regs *r, uint64_t flags, uint64_t stack, uint64_t ptid, uint64_t ctid, uint64_t tls) {
  struct fork_ctx *ctx = kmalloc(sizeof(struct fork_ctx));
  if (!ctx)
    return -ENOMEM;
  ctx->rax = 0;
  ctx->rbx = r->rbx;
  ctx->rcx = r->rcx;
  ctx->rdx = r->rdx;
  ctx->rsi = r->rsi;
  ctx->rdi = r->rdi;
  ctx->rbp = r->rbp;
  ctx->r8 = r->r8;
  ctx->r9 = r->r9;
  ctx->r10 = r->r10;
  ctx->r11 = r->r11;
  ctx->r12 = r->r12;
  ctx->r13 = r->r13;
  ctx->r14 = r->r14;
  ctx->r15 = r->r15;
  ctx->rip = r->saved_rip;
  ctx->rsp = r->saved_rsp;
  int thread = (flags & CLONE_THREAD) != 0;
  if (thread && (!(flags & CLONE_VM) || !(flags & CLONE_SIGHAND))) {
    kfree(ctx);
    return -EINVAL;
  }
  if (stack) {
    if (stack < 0x10000 || stack >= 0x0000800000000000ULL) {
      kfree(ctx);
      return -EINVAL;
    }
    ctx->rsp = stack;
  }
  ctx->rflags = r->saved_rflags | 0x200;
  if (thread) {
    ctx->cr3 = current->cr3;
  } else {
    ctx->cr3 = (uint64_t)vm_clone_as((uint64_t *)current->cr3);
    if (!ctx->cr3) {
      kfree(ctx);
      return -ENOMEM;
    }
  }
  ctx->fsbase = (flags & CLONE_SETTLS) ? tls : current->fsbase;
  ctx->ctid = ctid;
  ctx->set_tid = (flags & CLONE_CHILD_SETTID) ? 1 : 0;
  ctx->clear_tid = (flags & CLONE_CHILD_CLEARTID) ? 1 : 0;
  int rc = thread ? thread_create_paused(fork_trampoline, ctx, "thread")
                  : kthread_create_paused(fork_trampoline, ctx, "fork");
  if (rc < 0) {
    if (!thread)
      vm_free_as((uint64_t *)ctx->cr3);
    kfree(ctx);
    return rc == -11 ? -EAGAIN : rc;
  }

  task_fpu_inherit(rc);
  task_exec_inherit(rc);
  if (flags & CLONE_PARENT_SETTID) {
    uint32_t tid = (uint32_t)rc;
    proc_user_write(ptid, &tid, 4);
  }
  if (thread) {
    task_start(rc);
    return rc;
  }
  proc_inherit_signals(rc);

  int parent_pid = current->tgid;
  if (parent_pid >= 0 && parent_pid < MAX_PROCS && rc >= 0 && rc < MAX_PROCS) {
    uint64_t fdflags;
    spin_lock_irqsave(fd_lock_of(parent_pid), &fdflags);
    memcpy(fdtables[rc], fdtables[parent_pid], sizeof(fdtables[0]));
    for (int i = 0; i < MAXFD; i++) {
      if (fdtables[rc][i].used)
        fd_inc_refs(&fdtables[rc][i]);
    }
    spin_unlock_irqrestore(fd_lock_of(parent_pid), fdflags);
    memcpy(cwd_table[rc], cwd_table[parent_pid], 256);
    {
      int la = parent_pid, lb = rc;
      if (la > lb) {
        int t = la;
        la = lb;
        lb = t;
      }
      uint64_t f1, f2 = 0;
      spin_lock_irqsave(&mmap_locks[la], &f1);
      if (lb != la)
        spin_lock_irqsave(&mmap_locks[lb], &f2);
      user_brk_base[rc] = user_brk_base[parent_pid];
      user_brk_cur[rc] = user_brk_cur[parent_pid];
      user_mmap_base[rc] = user_mmap_base[parent_pid];
      if (lb != la)
        spin_unlock_irqrestore(&mmap_locks[lb], f2);
      spin_unlock_irqrestore(&mmap_locks[la], f1);
    }
  }

  task_start(rc);
  return rc;
}

static int64_t sys_fork(struct pt_regs *r) {
  return do_clone(r, 0, 0, 0, 0, 0);
}

static int64_t sys_clone(struct pt_regs *r) {
  return do_clone(r, r->rdi, r->rsi, r->rdx, r->r10, r->r8);
}

static int64_t sys_dup2(int oldfd, int newfd) {
  if (oldfd < 0 || oldfd >= MAXFD)
    return -EBADF;
  if (newfd < 0 || newfd >= MAXFD)
    return -EBADF;
  int pid = fd_tgid();
  uint64_t flags;
  struct fdent repl;
  int had_repl = 0;
  spin_lock_irqsave(fd_lock_of(pid), &flags);
  if (!fdtables[pid][oldfd].used) {
    spin_unlock_irqrestore(fd_lock_of(pid), flags);
    return -EBADF;
  }
  if (oldfd == newfd) {
    spin_unlock_irqrestore(fd_lock_of(pid), flags);
    return newfd;
  }

  if (fdtables[pid][newfd].used) {
    repl = fdtables[pid][newfd];
    had_repl = 1;
  }
  fdtables[pid][newfd] = fdtables[pid][oldfd];
  fd_inc_refs(&fdtables[pid][newfd]);
  spin_unlock_irqrestore(fd_lock_of(pid), flags);

  if (had_repl)
    fd_close_entry(pid, newfd, &repl);
  return newfd;
}

static int64_t sys_chdir(const char *path) {
  if (!path)
    return -EFAULT;
  char abs_path[256];
  int64_t rr = resolve_user_at(AT_FDCWD, path, VFS_FOLLOW, abs_path,
                               sizeof(abs_path));
  if (rr)
    return rr;
  struct fs_file f;
  int or = vfs_open_resolved(abs_path, &f);
  if (or)
    return or;
  int isdir = (f.mode & 0170000) == 0040000;
  vfs_close(&f);
  if (!isdir)
    return -ENOTDIR;
  char *cwd = cwd_of();
  strncpy(cwd, abs_path, 255);
  cwd[255] = 0;
  return 0;
}

static int64_t sys_getcwd(char *buf, size_t size) {
  if (!buf || !access_ok(buf, size))
    return -EFAULT;

  char *cwd = cwd_of();
  size_t len = strlen(cwd);

  if (size < len + 1)
    return -ERANGE;

  memcpy(buf, cwd, len + 1);
  return (int64_t)len;
}

#define TIOCGWINSZ   0x5413
#define TIOCSWINSZ   0x5414
#define TCGETS       0x5401
#define TCSETS       0x5402
#define TCSETSW      0x5403
#define TCSETSF      0x5404
#define TIOCGPGRP    0x540F
#define TIOCSPGRP    0x5410
#define TIOCGPTN     0x80045430
#define TIOCSPTLCK   0x40045431
#define FIONREAD     0x541B
#define FIONBIO      0x5421

struct kernel_sockaddr_in {
  uint16_t family;
  uint16_t port;
  uint32_t addr;
  uint8_t zero[8];
};

struct kernel_ifreq {
  char name[16];
  uint16_t family;
  uint16_t port;
  uint32_t addr;
  uint8_t zero[16];
};

struct kernel_rtentry {
  uint64_t pad1;
  struct kernel_sockaddr_in dst;
  struct kernel_sockaddr_in gateway;
  struct kernel_sockaddr_in genmask;
  uint16_t flags;
  int16_t pad2;
  uint64_t pad3;
  void *pad4;
  int16_t metric;
  uint16_t pad5;
  void *dev;
  uint64_t mtu;
  uint64_t window;
  uint16_t irtt;
};

static void ifreq_fill_addr(struct kernel_ifreq *ifr, uint32_t addr) {
  ifr->family = 2;
  ifr->port = 0;
  ifr->addr = addr;
}

static int64_t sys_ioctl(int fd, unsigned long req, void *arg) {
  if (fd < 0 || fd >= MAXFD)
    return -EBADF;
  int pid = fd_tgid();
  uint64_t flags;
  spin_lock_irqsave(fd_lock_of(pid), &flags);
  if (!fdtables[pid][fd].used) {
    spin_unlock_irqrestore(fd_lock_of(pid), flags);
    return -EBADF;
  }
  if (req == FIONBIO) {
    if (!arg || !access_ok(arg, sizeof(int))) {
      spin_unlock_irqrestore(fd_lock_of(pid), flags);
      return -EFAULT;
    }
    int v = *(int *)arg;
    if (v)
      fdtables[pid][fd].flags |= O_NONBLOCK;
    else
      fdtables[pid][fd].flags &= ~O_NONBLOCK;
    spin_unlock_irqrestore(fd_lock_of(pid), flags);
    return 0;
  }
  struct tty *tty = (struct tty *)fdtables[pid][fd].f.tty;
  spin_unlock_irqrestore(fd_lock_of(pid), flags);

  if (tty) {
    
    switch (req) {
      case TCGETS:
        if (arg && access_ok(arg, sizeof(struct termios))) {
          memcpy(arg, &tty->termios, sizeof(struct termios));
        }
        return 0;
        
      case TCSETS:
      case TCSETSW:
      case TCSETSF:
        if (arg && access_ok(arg, sizeof(struct termios))) {
          memcpy(&tty->termios, arg, sizeof(struct termios));
        }
        return 0;
        
      case TIOCGWINSZ:
        if (arg && access_ok(arg, sizeof(struct winsize))) {
          memcpy(arg, &tty->winsize, sizeof(struct winsize));
        }
        return 0;
        
      case TIOCSWINSZ:
        if (arg && access_ok(arg, sizeof(struct winsize))) {
          memcpy(&tty->winsize, arg, sizeof(struct winsize));
        }
        return 0;
        
      case TIOCGPGRP:
        if (arg && access_ok(arg, sizeof(int))) {
          *(int *)arg = tty->pgrp ? tty->pgrp : (int)current->pid;
        }
        return 0;
        
      case TIOCSPGRP:
        if (arg && access_ok(arg, sizeof(int))) {
          tty->pgrp = *(int *)arg;
        }
        return 0;
        
      case FIONREAD:
        if (arg && access_ok(arg, sizeof(int))) {
          *(int *)arg = tty->read_count;
        }
        return 0;
        
      case TIOCGPTN:
        if (arg && access_ok(arg, sizeof(int))) {
          *(int *)arg = 0;
        }
        return 0;
      case TIOCSPTLCK:
        return 0;
    }
  }
#ifdef CONFIG_NET
  extern uint32_t my_mask;
  extern uint32_t my_gw;
  extern uint8_t my_mac[6];
  extern uint32_t my_ip;
  extern void net_set_ip(uint32_t);
  extern void net_set_mask(uint32_t);
  extern void net_set_gw(uint32_t);
  if (req == 0x8915 || req == 0x8916 || req == 0x8917 ||
      req == 0x8918 || req == 0x8919 || req == 0x891a ||
      req == 0x891b || req == 0x891c || req == 0x8913 ||
      req == 0x8914 || req == 0x8921 || req == 0x8927 ||
      req == 0x8933) {
    struct kernel_ifreq *ifr = arg;
    if (!ifr || !access_ok(ifr, sizeof(*ifr)))
      return -EFAULT;
    switch (req) {
    case 0x8915:
      ifreq_fill_addr(ifr, my_ip);
      return 0;
    case 0x8916:
      if (ifr->family != 0 && ifr->family != 2)
        return -EAFNOSUPPORT;
      net_set_ip(ifr->addr);
      return 0;
    case 0x8917:
      ifreq_fill_addr(ifr, my_gw);
      return 0;
    case 0x8918:
      if (ifr->family != 0 && ifr->family != 2)
        return -EAFNOSUPPORT;
      net_set_gw(ifr->addr);
      return 0;
    case 0x8919:
      ifreq_fill_addr(ifr, my_ip | ~my_mask);
      return 0;
    case 0x891a:
      return 0;
    case 0x891b:
      ifreq_fill_addr(ifr, my_mask);
      return 0;
    case 0x891c:
      if (ifr->family != 0 && ifr->family != 2)
        return -EAFNOSUPPORT;
      net_set_mask(ifr->addr);
      return 0;
    case 0x8913:
      ifr->family = 0x1043;
      ifr->port = 0;
      ifr->addr = 0;
      return 0;
    case 0x8914:
      return 0;
    case 0x8921:
      ifr->family = 1500;
      ifr->port = 0;
      return 0;
    case 0x8927:
      ifr->family = 1;
      memcpy(&ifr->port, my_mac, 6);
      return 0;
    case 0x8933:
      ifr->family = 1;
      ifr->port = 0;
      return 0;
    }
  }
  if (req == 0x890b || req == 0x890c) {
    struct kernel_rtentry *rt = arg;
    if (!rt || !access_ok(rt, sizeof(*rt)))
      return -EFAULT;
    if (req == 0x890b) {
      if ((rt->flags & 0x0002) && rt->dst.addr == 0 &&
          rt->genmask.addr == 0) {
        net_set_gw(rt->gateway.addr);
      }
      return 0;
    }
    if ((rt->flags & 0x0002) && rt->dst.addr == 0 &&
        rt->genmask.addr == 0 && rt->gateway.addr == my_gw) {
      net_set_gw(0);
    }
    return 0;
  }
#endif
  return -ENOTTY;
}

static int64_t sys_rt_sigaction(int sig, const void *act, void *oact, size_t sz) {
  if (!current) return -ESRCH;
  if (sz != 8) return -EINVAL;
  if (sig < 1 || sig >= 64) return -EINVAL;
  if (act && (sig == SIGKILL || sig == SIGSTOP)) return -EINVAL;
  struct ksigaction n, o;
  int have_new = 0;
  if (oact && !access_ok(oact, sizeof(struct ksigaction))) return -EFAULT;
  if (act) {
    if (!access_ok(act, sizeof(struct ksigaction))) return -EFAULT;
    memcpy(&n, act, sizeof n);
    n.mask <<= 1;
    n.mask &= ~((1ULL << SIGKILL) | (1ULL << SIGSTOP));
    have_new = 1;
  }
  proc_sigaction(sig, have_new ? &n : 0, oact ? &o : 0);
  if (oact) {
    o.mask >>= 1;
    memcpy(oact, &o, sizeof(struct ksigaction));
  }
  if (have_new &&
      (n.handler == SIG_IGN ||
       (n.handler == SIG_DFL &&
        (sig == SIGCHLD || sig == SIGURG || sig == SIGWINCH)))) {
    __atomic_fetch_and(&current->sig_pending, ~(1ULL << sig),
                       __ATOMIC_ACQ_REL);
  }
  return 0;
}
static int64_t sys_rt_sigprocmask(int how, const void *set, void *oldset, size_t sz) {
  (void)sz;
  if (!current) return -ESRCH;

  uint64_t cur_mask = __atomic_load_n(&current->sig_mask, __ATOMIC_ACQUIRE);
  if (oldset && access_ok(oldset, sizeof(uint64_t))) {
    *(uint64_t *)oldset = cur_mask >> 1;
  }

  if (set && access_ok(set, sizeof(uint64_t))) {
    uint64_t unmaskable = (1ULL << SIGKILL) | (1ULL << SIGSTOP);
    uint64_t new_mask = (*(uint64_t *)set << 1) & ~unmaskable;

    switch (how) {
      case 0:
        __atomic_fetch_or(&current->sig_mask, new_mask, __ATOMIC_ACQ_REL);
        break;
      case 1:
        __atomic_fetch_and(&current->sig_mask, ~new_mask, __ATOMIC_ACQ_REL);
        break;
      case 2:
        __atomic_store_n(&current->sig_mask, new_mask, __ATOMIC_RELEASE);
        break;
      default:
        return -EINVAL;
    }
  }

  return 0;
}

static int64_t sys_rt_sigreturn(struct pt_regs *r) {
  if (!current) return -ESRCH;
  return proc_sigreturn(r);
}

static int64_t sys_sigaltstack(const void *ss, void *old_ss) {
  struct kstack_t { uint64_t sp; int32_t flags; int32_t pad; uint64_t size; };
  if (!current) return -ESRCH;
  if (old_ss) {
    if (!access_ok(old_ss, sizeof(struct kstack_t))) return -EFAULT;
    struct kstack_t o;
    o.sp = current->alt_sp;
    o.size = current->alt_size;
    o.pad = 0;
    o.flags = (int32_t)current->alt_flags;
    memcpy(old_ss, &o, sizeof o);
  }
  if (ss) {
    if (!access_ok(ss, sizeof(struct kstack_t))) return -EFAULT;
    struct kstack_t n;
    memcpy(&n, ss, sizeof n);
    if (n.flags & 2) {
      current->alt_sp = 0;
      current->alt_size = 0;
      current->alt_flags = 2;
    } else {
      if (n.size < 2048) return -ENOMEM;
      current->alt_sp = n.sp;
      current->alt_size = n.size;
      current->alt_flags = 0;
    }
  }
  return 0;
}

static int64_t sys_sysinfo(void *si) {
  if (!access_ok(si, 112))
    return -EFAULT;
  memset(si, 0, 112);
  return 0;
}

struct tms {
  uint64_t tms_utime;
  uint64_t tms_stime;
  uint64_t tms_cutime;
  uint64_t tms_cstime;
};

static uint64_t ticks_to_user(uint64_t t) {
#ifdef CONFIG_SCHED_HZ
  return t * 100ULL / CONFIG_SCHED_HZ;
#else
  return t;
#endif
}

static int64_t sys_times(struct tms *buf) {
  if (buf) {
    if (!access_ok(buf, sizeof(struct tms)))
      return -EFAULT;
    struct tms t;
    memset(&t, 0, sizeof t);
    if (current) {
      t.tms_utime = ticks_to_user(current->utime_ticks);
      t.tms_stime = ticks_to_user(current->stime_ticks);
      t.tms_cutime = ticks_to_user(current->child_utime_ticks);
      t.tms_cstime = ticks_to_user(current->child_stime_ticks);
    }
    memcpy(buf, &t, sizeof t);
  }
  return (int64_t)ticks_to_user(timer_ticks);
}

struct rusage {
  uint64_t ru_utime_tv_sec;
  uint64_t ru_utime_tv_usec;
  uint64_t ru_stime_tv_sec;
  uint64_t ru_stime_tv_usec;
  int64_t ru_maxrss;
  int64_t ru_ixrss;
  int64_t ru_idrss;
  int64_t ru_isrss;
  int64_t ru_minflt;
  int64_t ru_majflt;
  int64_t ru_nswap;
  int64_t ru_inblock;
  int64_t ru_oublock;
  int64_t ru_msgsnd;
  int64_t ru_msgrcv;
  int64_t ru_nsignals;
  int64_t ru_nvcsw;
  int64_t ru_nivcsw;
};

static int64_t sys_getrusage(int who, struct rusage *usage) {
  if (!usage)
    return -EFAULT;
  if (!access_ok(usage, sizeof(struct rusage)))
    return -EFAULT;
  struct rusage ru;
  memset(&ru, 0, sizeof ru);
  if (current) {
    uint64_t ut = current->utime_ticks;
    uint64_t st = current->stime_ticks;
    if (who == -1) {
      ut = current->child_utime_ticks;
      st = current->child_stime_ticks;
    }
    uint64_t ut_ns = ut * (1000000000ULL / (CONFIG_SCHED_HZ ? CONFIG_SCHED_HZ : 100));
    uint64_t st_ns = st * (1000000000ULL / (CONFIG_SCHED_HZ ? CONFIG_SCHED_HZ : 100));
    ru.ru_utime_tv_sec = ut_ns / 1000000000ULL;
    ru.ru_utime_tv_usec = (ut_ns % 1000000000ULL) / 1000ULL;
    ru.ru_stime_tv_sec = st_ns / 1000000000ULL;
    ru.ru_stime_tv_usec = (st_ns % 1000000000ULL) / 1000ULL;
  }
  memcpy(usage, &ru, sizeof ru);
  return 0;
}

static int64_t sys_renameat2(int olddfd, const char *oldpath, int newdfd,
                             const char *newpath, unsigned int flags) {
    if (!oldpath || !newpath) return -EFAULT;
    if (flags) return -EINVAL;

    char old_res[256], new_res[256];
    int64_t rr = resolve_user_at(olddfd, oldpath, 0, old_res,
                                 sizeof(old_res));
    if (rr)
        return rr;
    rr = resolve_user_at(newdfd, newpath, VFS_ALLOW_MISSING, new_res,
                         sizeof(new_res));
    if (rr)
        return rr;

    struct mount_point *mp = find_mount(old_res);
    struct mount_point *mp_new = find_mount(new_res);
    if (!mp || !mp_new) return -ENOENT;
    if (mp != mp_new) goto fallback_copy_delete;

    const char *rel_old = get_relative_path(old_res, mp);
    const char *rel_new = get_relative_path(new_res, mp);

    if (mp->ops->rename) {
        int ret = mp->ops->rename(mp->sb, rel_old, rel_new);
        if (ret == 0) return 0;
        if (ret != -EXDEV && ret != -ENOSYS) return ret;
    }

fallback_copy_delete: {
    struct fs_file f_old, f_new;
    if (vfs_open(old_res, &f_old) != 0) return -ENOENT;
    
    if (f_old.mode & 0040000) {
        vfs_close(&f_old);
        return -EISDIR;
    }

    vfs_unlink(new_res);
    if (vfs_create(new_res) != 0) { vfs_close(&f_old); return -EACCES; }
    if (vfs_open(new_res, &f_new) != 0) { vfs_close(&f_old); return -EACCES; }

    uint8_t buf[4096];
    int64_t bytes_read;
    while ((bytes_read = vfs_read(&f_old, buf, sizeof(buf))) > 0) {
        vfs_write(&f_new, buf, bytes_read);
    }

    vfs_close(&f_old);
    vfs_close(&f_new);
    vfs_unlink(old_res);

    return 0;
}
}

static int64_t sys_renameat(int olddfd, const char *oldpath, int newdfd,
                            const char *newpath) {
    return sys_renameat2(olddfd, oldpath, newdfd, newpath, 0);
}

static int64_t sys_rename(const char *oldpath, const char *newpath) {
    return sys_renameat2(AT_FDCWD, oldpath, AT_FDCWD, newpath, 0);
}

static int64_t sys_reboot(int magic1, int magic2, int cmd, void *arg) {
    (void)magic1; (void)magic2; (void)cmd; (void)arg;
    acpi_shutdown();
    return -EFAULT;
}

int64_t sys_kill(int pid, int sig) {
  if (sig < 0 || sig >= 64) return -EINVAL;
  return proc_kill(pid, sig);
}

static int64_t sys_tkill_nr(int tid, int sig) {
  if (tid <= 0 || sig < 0 || sig >= 64) return -EINVAL;
  return proc_tgkill(0, tid, sig);
}

static int64_t sys_tgkill_nr(int tgid, int tid, int sig) {
  if (tid <= 0 || tgid <= 0 || sig < 0 || sig >= 64) return -EINVAL;
  return proc_tgkill(tgid, tid, sig);
}

#define POLLIN 0x001
#define POLLOUT 0x004
#define POLLERR 0x008
#define POLLHUP 0x010
#define POLLNVAL 0x020
#define KFD_SET_SIZE 128

struct pollfd {
  int fd;
  short events;
  short revents;
};

struct kfdset {
  uint64_t bits[KFD_SET_SIZE / 8];
};

static int fd_readable(int fd) {
  if (fd < 0 || fd >= MAXFD)
    return 0;
  int pid = fd_tgid();
  uint64_t flags;
  char path[128];
  spin_lock_irqsave(fd_lock_of(pid), &flags);
  if (!fdtables[pid][fd].used) {
    spin_unlock_irqrestore(fd_lock_of(pid), flags);
    return 0;
  }
#ifdef CONFIG_TTY
  void *tty = fdtables[pid][fd].f.tty;
#endif
  struct pipe_buf *pb = fdtables[pid][fd].f.priv;
  copy_str(path, fdtables[pid][fd].path, 128);
  spin_unlock_irqrestore(fd_lock_of(pid), flags);
#ifdef CONFIG_TTY
  if (tty)
    return ((struct tty *)tty)->read_count > 0;
#endif
  if (strcmp(path, "/eventfd") == 0) {
    struct eventfd_ctx *ctx = (struct eventfd_ctx *)pb;
    return ctx && ctx->count > 0;
  }
  if (strcmp(path, "/pipe/read") == 0) {
    if (!pb)
      return 1;
    return pb->count > 0 || pb->write_closed;
  }
  if (strcmp(path, "/pipe/write") == 0)
    return 0;
#ifdef CONFIG_NET
  if (strncmp(path, "/net/", 5) == 0)
    return net_socket_readable(fd);
#endif
  return 1;
}

static int fd_writable(int fd) {
  if (fd < 0 || fd >= MAXFD)
    return 0;
  int pid = fd_tgid();
  uint64_t flags;
  char path[128];
  spin_lock_irqsave(fd_lock_of(pid), &flags);
  if (!fdtables[pid][fd].used) {
    spin_unlock_irqrestore(fd_lock_of(pid), flags);
    return 0;
  }
#ifdef CONFIG_TTY
  void *tty = fdtables[pid][fd].f.tty;
#endif
  struct pipe_buf *pb = fdtables[pid][fd].f.priv;
  copy_str(path, fdtables[pid][fd].path, 128);
  spin_unlock_irqrestore(fd_lock_of(pid), flags);
#ifdef CONFIG_TTY
  if (tty)
    return 1;
#endif
  if (strcmp(path, "/eventfd") == 0) {
    struct eventfd_ctx *ctx = (struct eventfd_ctx *)pb;
    return ctx && ctx->count < EVENTFD_COUNT_MAX;
  }
  if (strcmp(path, "/pipe/read") == 0)
    return 0;
  if (strcmp(path, "/pipe/write") == 0) {
    if (!pb)
      return 0;
    return pb->count < 4096;
  }
#ifdef CONFIG_NET
  if (strncmp(path, "/net/", 5) == 0)
    return net_socket_writable(fd);
#endif
  return 1;
}

static short fd_poll_events(int fd, short events) {
  if (fd < 0 || fd >= MAXFD)
    return POLLNVAL;
  int pid = fd_tgid();
  uint64_t flags;
  char path[128];
  spin_lock_irqsave(fd_lock_of(pid), &flags);
  if (!fdtables[pid][fd].used) {
    spin_unlock_irqrestore(fd_lock_of(pid), flags);
    return POLLNVAL;
  }
  copy_str(path, fdtables[pid][fd].path, 128);
  spin_unlock_irqrestore(fd_lock_of(pid), flags);
#ifdef CONFIG_NET
  if (strncmp(path, "/net/", 5) == 0) {
    short raw = (short)net_socket_events(fd);
    short r = raw & (POLLERR | POLLHUP);
    if ((events & POLLIN) && (raw & POLLIN))
      r |= POLLIN;
    if ((events & POLLOUT) && (raw & POLLOUT))
      r |= POLLOUT;
    return r;
  }
#endif
  short r = 0;
  if ((events & (POLLIN | POLLHUP)) && fd_readable(fd))
    r |= POLLIN;
  if ((events & POLLOUT) && fd_writable(fd))
    r |= POLLOUT;
  return r;
}

static int64_t poll_common(struct pollfd *fds, unsigned int nfds,
                           int64_t timeout_ns, int has_deadline) {
  if (nfds > 0) {
    if ((uint64_t)nfds > USER_SPACE_LIMIT / sizeof(struct pollfd))
      return -EINVAL;
    if (!access_ok(fds, (size_t)nfds * sizeof(struct pollfd)))
      return -EFAULT;
  }
  uint64_t start = now_ns();
  for (;;) {
#ifdef CONFIG_NET
    net_poll_rx();
#endif
    int ready = 0;
    for (unsigned int i = 0; i < nfds; i++) {
      short rev = 0;
      if (fds[i].fd >= 0)
        rev = fd_poll_events(fds[i].fd, fds[i].events);
      fds[i].revents = rev;
      if (rev)
        ready++;
    }
    if (ready)
      return ready;
    if (current &&
        __atomic_load_n(&current->sig_pending, __ATOMIC_ACQUIRE))
      return -EINTR;
    if (has_deadline && now_ns() - start >= (uint64_t)timeout_ns)
      return 0;
    yield();
  }
}

static int64_t sys_poll(struct pollfd *fds, unsigned int nfds, int timeout) {
  int has_deadline = timeout >= 0;
  int64_t ns = has_deadline ? (int64_t)timeout * 1000000LL : 0;
  return poll_common(fds, nfds, ns, has_deadline);
}

static int64_t sys_ppoll(struct pollfd *fds, unsigned int nfds,
                         const struct timespec *timeout, const void *sigmask,
                         size_t sigsetsize) {
  (void)sigmask;
  (void)sigsetsize;
  int has_deadline = 0;
  int64_t ns = 0;
  if (timeout) {
    if (!access_ok(timeout, sizeof(struct timespec)))
      return -EFAULT;
    has_deadline = 1;
    ns = timeout->tv_sec * 1000000000LL + timeout->tv_nsec;
    if (ns < 0)
      ns = 0;
  }
  return poll_common(fds, nfds, ns, has_deadline);
}

#define EPOLL_CTL_ADD 1
#define EPOLL_CTL_DEL 2
#define EPOLL_CTL_MOD 3
#define EPOLLIN 0x001
#define EPOLLOUT 0x004
#define EPOLLERR 0x008
#define EPOLLHUP 0x010
#define EPOLLRDHUP 0x2000
#define MAX_EPOLL 8
#define MAX_EPOLL_ENTRIES 32

struct epoll_event {
  uint32_t events;
  uint64_t data;
} __attribute__((packed));

struct epoll_entry {
  int used;
  int fd;
  uint32_t events;
  uint64_t data;
};

struct epoll_inst {
  int used;
  int tgid;
  int fd;
  struct epoll_entry entries[MAX_EPOLL_ENTRIES];
};

static struct epoll_inst epolls[MAX_EPOLL];

static struct epoll_inst *epoll_find(int tgid, int fd) {
  for (int i = 0; i < MAX_EPOLL; i++)
    if (epolls[i].used && epolls[i].tgid == tgid && epolls[i].fd == fd)
      return &epolls[i];
  return NULL;
}

static void epoll_forget_fd(int tgid, int fd) {
  for (int i = 0; i < MAX_EPOLL; i++) {
    if (!epolls[i].used || epolls[i].tgid != tgid)
      continue;
    for (int j = 0; j < MAX_EPOLL_ENTRIES; j++)
      if (epolls[i].entries[j].used && epolls[i].entries[j].fd == fd)
        epolls[i].entries[j].used = 0;
  }
}

static void epoll_release(int tgid, int fd) {
  struct epoll_inst *ep = epoll_find(tgid, fd);
  if (ep)
    memset(ep, 0, sizeof(*ep));
}

static int64_t sys_epoll_create(int flags) {
  (void)flags;
  int tgid = current ? current->tgid : 0;
  struct epoll_inst *ep = NULL;
  for (int i = 0; i < MAX_EPOLL; i++) {
    if (!epolls[i].used) {
      ep = &epolls[i];
      break;
    }
  }
  if (!ep)
    return -EMFILE;
  uint64_t irqfl;
  spin_lock_irqsave(fd_lock_of(tgid), &irqfl);
  int fd = fd_alloc_locked();
  if (fd < 0) {
    spin_unlock_irqrestore(fd_lock_of(tgid), irqfl);
    return fd;
  }
  memset(ep, 0, sizeof(*ep));
  memset(&fdtables[tgid][fd], 0, sizeof(struct fdent));
  fdtables[tgid][fd].used = 1;
  copy_str(fdtables[tgid][fd].path, "/epoll", 128);
  ep->used = 1;
  ep->tgid = tgid;
  ep->fd = fd;
  spin_unlock_irqrestore(fd_lock_of(tgid), irqfl);
  return fd;
}

static int64_t sys_epoll_ctl(int epfd, int op, int fd,
                             struct epoll_event *event) {
  int tgid = current ? current->tgid : 0;
  struct epoll_inst *ep = epoll_find(tgid, epfd);
  if (!ep)
    return -EBADF;
  if (fd < 0 || fd >= MAXFD)
    return -EBADF;
  uint64_t flags;
  spin_lock_irqsave(fd_lock_of(tgid), &flags);
  int fd_used = fdtables[tgid][fd].used;
  spin_unlock_irqrestore(fd_lock_of(tgid), flags);
  if (!fd_used)
    return -EBADF;
  if (fd == epfd)
    return -EINVAL;
  struct epoll_entry *slot = NULL;
  for (int i = 0; i < MAX_EPOLL_ENTRIES; i++) {
    if (ep->entries[i].used && ep->entries[i].fd == fd) {
      slot = &ep->entries[i];
      break;
    }
  }
  if (op == EPOLL_CTL_DEL) {
    if (!slot)
      return -ENOENT;
    slot->used = 0;
    return 0;
  }
  if (op != EPOLL_CTL_ADD && op != EPOLL_CTL_MOD)
    return -EINVAL;
  if (!event || !access_ok(event, sizeof(struct epoll_event)))
    return -EFAULT;
  if (op == EPOLL_CTL_ADD) {
    if (slot)
      return -EEXIST;
    for (int i = 0; i < MAX_EPOLL_ENTRIES; i++) {
      if (!ep->entries[i].used) {
        slot = &ep->entries[i];
        break;
      }
    }
    if (!slot)
      return -ENOSPC;
    slot->used = 1;
    slot->fd = fd;
  } else if (!slot) {
    return -ENOENT;
  }
  slot->events = event->events;
  slot->data = event->data;
  return 0;
}

static int64_t epoll_wait_common(int epfd, struct epoll_event *events,
                                 int maxevents, int64_t timeout_ns,
                                 int has_deadline) {
  int tgid = current ? current->tgid : 0;
  struct epoll_inst *ep = epoll_find(tgid, epfd);
  if (!ep)
    return -EBADF;
  if (maxevents <= 0)
    return -EINVAL;
  if (!access_ok(events, (size_t)maxevents * sizeof(struct epoll_event)))
    return -EFAULT;
  uint64_t start = now_ns();
  for (;;) {
#ifdef CONFIG_NET
    net_poll_rx();
#endif
    int ready = 0;
    for (int i = 0; i < MAX_EPOLL_ENTRIES && ready < maxevents; i++) {
      struct epoll_entry *en = &ep->entries[i];
      if (!en->used)
        continue;
      short rev = fd_poll_events(en->fd, (short)(en->events & (EPOLLIN | EPOLLOUT)));
      if (!rev)
        continue;
      uint32_t ev = en->events & (EPOLLIN | EPOLLOUT | EPOLLRDHUP);
      if (rev & POLLIN)
        ev |= EPOLLIN;
      if (rev & POLLOUT)
        ev |= EPOLLOUT;
      if (rev & POLLHUP)
        ev |= EPOLLHUP;
      if (rev & POLLERR)
        ev |= EPOLLERR;
      events[ready].events = ev;
      events[ready].data = en->data;
      ready++;
    }
    if (ready)
      return ready;
    if (current &&
        __atomic_load_n(&current->sig_pending, __ATOMIC_ACQUIRE))
      return -EINTR;
    if (has_deadline && now_ns() - start >= (uint64_t)timeout_ns)
      return 0;
    yield();
  }
}

static int64_t sys_epoll_wait(int epfd, struct epoll_event *events,
                              int maxevents, int timeout) {
  int has_deadline = timeout >= 0;
  int64_t ns = has_deadline ? (int64_t)timeout * 1000000LL : 0;
  return epoll_wait_common(epfd, events, maxevents, ns, has_deadline);
}

static int64_t sys_epoll_pwait(int epfd, struct epoll_event *events,
                               int maxevents, int timeout,
                               const void *sigmask, size_t sigsetsize) {
  (void)sigmask;
  (void)sigsetsize;
  int has_deadline = timeout >= 0;
  int64_t ns = has_deadline ? (int64_t)timeout * 1000000LL : 0;
  return epoll_wait_common(epfd, events, maxevents, ns, has_deadline);
}

static int64_t sys_epoll_pwait2(int epfd, struct epoll_event *events,
                                int maxevents, const struct timespec *timeout,
                                const void *sigmask, size_t sigsetsize) {
  (void)sigmask;
  (void)sigsetsize;
  int has_deadline = 0;
  int64_t ns = 0;
  if (timeout) {
    if (!access_ok(timeout, sizeof(struct timespec)))
      return -EFAULT;
    has_deadline = 1;
    ns = timeout->tv_sec * 1000000000LL + timeout->tv_nsec;
    if (ns < 0)
      ns = 0;
  }
  return epoll_wait_common(epfd, events, maxevents, ns, has_deadline);
}

static int64_t select_common(int nfds, struct kfdset *r, struct kfdset *w,
                             struct kfdset *e, int64_t timeout_ns,
                             int has_deadline) {
  if (nfds < 0)
    return -EINVAL;
  int limit = nfds > MAXFD ? MAXFD : nfds;
  struct kfdset orig_r, orig_w;
  if (r)
    orig_r = *r;
  if (w)
    orig_w = *w;
  uint64_t start = now_ns();
  for (;;) {
#ifdef CONFIG_NET
    net_poll_rx();
#endif
    int ready = 0;
    if (r)
      *r = orig_r;
    if (w)
      *w = orig_w;
    for (int fd = 0; fd < limit; fd++) {
      int isr = r && ((orig_r.bits[fd >> 6] >> (fd & 63)) & 1);
      int isw = w && ((orig_w.bits[fd >> 6] >> (fd & 63)) & 1);
      if (!isr && !isw)
        continue;
      int rr = isr && fd_readable(fd);
      int ww = isw && fd_writable(fd);
      if (!rr && r)
        r->bits[fd >> 6] &= ~(1ULL << (fd & 63));
      if (!ww && w)
        w->bits[fd >> 6] &= ~(1ULL << (fd & 63));
      if (rr || ww)
        ready++;
    }
    if (e)
      memset(e->bits, 0, sizeof(e->bits));
    if (ready)
      return ready;
    if (current &&
        __atomic_load_n(&current->sig_pending, __ATOMIC_ACQUIRE))
      return -EINTR;
    if (has_deadline && now_ns() - start >= (uint64_t)timeout_ns)
      return 0;
    yield();
  }
}

static int64_t sys_select(int nfds, void *rfds, void *wfds, void *efds,
                          struct timeval *timeout) {
  struct kfdset r, w, e;
  struct kfdset *rp = NULL, *wp = NULL, *ep = NULL;
  if (rfds) {
    if (!access_ok(rfds, KFD_SET_SIZE))
      return -EFAULT;
    memcpy(&r, rfds, KFD_SET_SIZE);
    rp = &r;
  }
  if (wfds) {
    if (!access_ok(wfds, KFD_SET_SIZE))
      return -EFAULT;
    memcpy(&w, wfds, KFD_SET_SIZE);
    wp = &w;
  }
  if (efds) {
    if (!access_ok(efds, KFD_SET_SIZE))
      return -EFAULT;
    memcpy(&e, efds, KFD_SET_SIZE);
    ep = &e;
  }
  int has_deadline = 0;
  int64_t ns = 0;
  if (timeout) {
    if (!access_ok(timeout, sizeof(struct timeval)))
      return -EFAULT;
    has_deadline = 1;
    ns = timeout->tv_sec * 1000000000LL + timeout->tv_usec * 1000LL;
    if (ns < 0)
      ns = 0;
  }
  int64_t ret = select_common(nfds, rp, wp, ep, ns, has_deadline);
  if (ret < 0)
    return ret;
  if (rfds)
    memcpy(rfds, &r, KFD_SET_SIZE);
  if (wfds)
    memcpy(wfds, &w, KFD_SET_SIZE);
  if (efds)
    memcpy(efds, &e, KFD_SET_SIZE);
  return ret;
}

static int64_t sys_pselect6(int nfds, void *rfds, void *wfds, void *efds,
                            struct timespec *timeout, const void *sigmask) {
  (void)sigmask;
  struct kfdset r, w, e;
  struct kfdset *rp = NULL, *wp = NULL, *ep = NULL;
  if (rfds) {
    if (!access_ok(rfds, KFD_SET_SIZE))
      return -EFAULT;
    memcpy(&r, rfds, KFD_SET_SIZE);
    rp = &r;
  }
  if (wfds) {
    if (!access_ok(wfds, KFD_SET_SIZE))
      return -EFAULT;
    memcpy(&w, wfds, KFD_SET_SIZE);
    wp = &w;
  }
  if (efds) {
    if (!access_ok(efds, KFD_SET_SIZE))
      return -EFAULT;
    memcpy(&e, efds, KFD_SET_SIZE);
    ep = &e;
  }
  int has_deadline = 0;
  int64_t ns = 0;
  if (timeout) {
    if (!access_ok(timeout, sizeof(struct timespec)))
      return -EFAULT;
    has_deadline = 1;
    ns = timeout->tv_sec * 1000000000LL + timeout->tv_nsec;
    if (ns < 0)
      ns = 0;
  }
  int64_t ret = select_common(nfds, rp, wp, ep, ns, has_deadline);
  if (ret < 0)
    return ret;
  if (rfds)
    memcpy(rfds, &r, KFD_SET_SIZE);
  if (wfds)
    memcpy(wfds, &w, KFD_SET_SIZE);
  if (efds)
    memcpy(efds, &e, KFD_SET_SIZE);
  return ret;
}

static int64_t syscall_dispatch_inner(struct pt_regs *r);
static int user_ctx_valid(struct pt_regs *r) {
  if (!r)
    return 0;
  if (r->saved_rip >= USER_SPACE_LIMIT)
    return 0;
  if (r->saved_rsp >= USER_SPACE_LIMIT)
    return 0;
  return 1;
}
int64_t syscall_dispatch(struct pt_regs *r) {
  if (!user_ctx_valid(r))
    kill_current(SIGSEGV);
  int64_t ret = syscall_dispatch_inner(r);
  if (current &&
      __atomic_load_n(&current->sig_pending, __ATOMIC_ACQUIRE)) {
    r->rax = (uint64_t)ret;
    proc_deliver_regs(r);
  }
  if (!user_ctx_valid(r))
    kill_current(SIGSEGV);
  return ret;
}

static int64_t syscall_dispatch_inner(struct pt_regs *r) {
#ifdef CONFIG_DEBUG_SYSCALL
  {
    static int tc = 0;
    if (tc < 200) {
      tc++;
      con_puts("[s] ");
      put_u64(r->rax);
      con_puts(" ");
    }
  }
#endif

  switch (r->rax) {
  case 0:
    return sys_readfd((int)r->rdi, (void *)r->rsi, r->rdx);
  case 1:
    return sys_writefd((int)r->rdi, (const char *)r->rsi, r->rdx);
  case 2:
    return sys_openat(AT_FDCWD, (const char *)r->rdi, (int)r->rsi, (int)r->rdx);
  case 3:
    return sys_closefd((int)r->rdi);
  case 4:
    return stat_path_at(AT_FDCWD, (const char *)r->rdi, 1,
                        (void *)r->rsi);
  case 5:
    return sys_fstatfd((int)r->rdi, (void *)r->rsi);
  case 6:
    return stat_path_at(AT_FDCWD, (const char *)r->rdi, 0,
                        (void *)r->rsi);
  case 7:
    return sys_poll((struct pollfd *)r->rdi, (unsigned int)r->rsi,
                    (int)r->rdx);
  case 23:
    return sys_select((int)r->rdi, (void *)r->rsi, (void *)r->rdx,
                      (void *)r->r10, (struct timeval *)r->r8);
  case 270:
    return sys_pselect6((int)r->rdi, (void *)r->rsi, (void *)r->rdx,
                        (void *)r->r10, (struct timespec *)r->r8,
                        (const void *)r->r9);
  case 271:
    return sys_ppoll((struct pollfd *)r->rdi, (unsigned int)r->rsi,
                     (const struct timespec *)r->rdx, (const void *)r->r10,
                     (size_t)r->r8);
  case 8:
    return sys_lseekfd((int)r->rdi, (long)r->rsi, (int)r->rdx);
  case 17:
    return sys_pread((int)r->rdi, (void *)r->rsi, r->rdx, r->r10);
  case 18:
    return sys_pwrite((int)r->rdi, (void *)r->rsi, r->rdx, r->r10);
  case 19: {
    int64_t t = 0;
    for (int i = 0; i < (int)r->rdx; i++)
      t += sys_readfd((int)r->rdi, ((const struct iovec *)r->rsi)[i].iov_base,
                      ((const struct iovec *)r->rsi)[i].iov_len);
    return t;
  }
  case 24:
    yield();
    return 0;
  case 28:
    return 0;
  case 56:
    return sys_clone(r);
  case 57: {
    int64_t ret = sys_fork(r);
    return ret;
  }
  case 74:
  case 75:
    return 0;
  case 76:
    return sys_truncate((const char *)r->rdi, r->rsi);
  case 77:
    return sys_ftruncate((int)r->rdi, r->rsi);
  case 83:
    return sys_mkdir((const char *)r->rdi, (uint32_t)r->rsi);
  case 258:
    return sys_mkdirat((int)r->rdi, (const char *)r->rsi, (uint32_t)r->rdx);
  case 88:
    return sys_symlink((const char *)r->rdi, (const char *)r->rsi);
  case 137:
    return sys_statfs((const char *)r->rdi, (void *)r->rsi);
  case 138:
    return sys_fstatfs((int)r->rdi, (void *)r->rsi);
  case 265:
    return sys_linkat((int)r->rdi, (const char *)r->rsi, (int)r->rdx,
                      (const char *)r->r10, (int)r->r8);
  case 266:
    return sys_symlinkat((const char *)r->rdi, (int)r->rsi,
                         (const char *)r->rdx);
  case 84:
    return sys_rmdir((const char *)r->rdi);
  case 87:
    return sys_unlink((const char *)r->rdi);
  case 90:
  case 91:
  case 93:
  case 94:
    return 0;
  case 95:
    return 0022;
  case 109:
    return sys_setpgid((int)r->rdi, (int)r->rsi);
  case 111:
    return sys_getpgrp();
  case 140:
    return sys_getpriority((int)r->rdi, (int)r->rsi);
  case 141:
    return sys_setpriority((int)r->rdi, (int)r->rsi, (int)r->rdx);
  case 142:
    return sys_sched_setparam((int)r->rdi, (const void *)r->rsi);
  case 143:
    return sys_sched_getparam((int)r->rdi, (void *)r->rsi);
  case 144:
    return sys_sched_setscheduler((int)r->rdi, (int)r->rsi,
                                  (const void *)r->rdx);
  case 145:
    return sys_sched_getscheduler((int)r->rdi);
  case 146:
    return sys_sched_priority((int)r->rdi, 1);
  case 147:
    return sys_sched_priority((int)r->rdi, 0);
  case 157:
    return 0;
  case 202:
    return sys_futex(r);
  case 217:
    return sys_getdents64((int)r->rdi, (void *)r->rsi, r->rdx);
  case 213:
    return sys_epoll_create((int)r->rdi);
  case 291:
    return sys_epoll_create((int)r->rdi);
  case 232:
    return sys_epoll_wait((int)r->rdi, (struct epoll_event *)r->rsi,
                          (int)r->rdx, (int)r->r10);
  case 233:
    return sys_epoll_ctl((int)r->rdi, (int)r->rsi, (int)r->rdx,
                         (struct epoll_event *)r->r10);
  case 281:
    return sys_epoll_pwait((int)r->rdi, (struct epoll_event *)r->rsi,
                           (int)r->rdx, (int)r->r10,
                           (const void *)r->r8, (size_t)r->r9);
  case 441:
    return sys_epoll_pwait2((int)r->rdi, (struct epoll_event *)r->rsi,
                            (int)r->rdx, (const struct timespec *)r->r10,
                            (const void *)r->r8, (size_t)r->r9);
  case 229:
    return 0;
  case 235:
    return sys_utimes((const char *)r->rdi, (const void *)r->rsi);
  case 262:
    return stat_path_at((int)r->rdi, (const char *)r->rsi,
                        !((int)r->r10 & AT_SYMLINK_NOFOLLOW),
                        (void *)r->rdx);
  case 263:
    return sys_unlinkat((int)r->rdi, (const char *)r->rsi, (int)r->rdx);
  case 269:
    return sys_faccessat((int)r->rdi, (const char *)r->rsi, (int)r->rdx, 0);
  case 280:
    return sys_utimensat((int)r->rdi, (const char *)r->rsi,
                         (const void *)r->rdx, (int)r->r10);
  case 309:
    return 0;
  case 332:
    return sys_statx((int)r->rdi, (const char *)r->rsi, (int)r->rdx,
                     (unsigned int)r->r10, (struct statx *)r->r8);
  case 9:
    return sys_mmap(r->rdi, r->rsi, (int)r->rdx, (int)r->r10, (int)r->r8,
                    r->r9);
  case 10:
    return sys_mprotect(r->rdi, r->rsi, (int)r->rdx);
  case 11:
    return sys_munmap(r->rdi, r->rsi);
  case 12:
    return sys_brk(r->rdi);
  case 13:
    return sys_rt_sigaction((int)r->rdi, (const void *)r->rsi, (void *)r->rdx,
                            (size_t)r->r10);
  case 14:
    return sys_rt_sigprocmask((int)r->rdi, (const void *)r->rsi, (void *)r->rdx,
                              (size_t)r->r10);
	case 15:
  	return sys_rt_sigreturn(r);
  case 16:
    return sys_ioctl((int)r->rdi, r->rsi, (void *)r->rdx);
  case 20:
    return sys_writevfd((int)r->rdi, (const struct iovec *)r->rsi, (int)r->rdx);
  case 21:
    return sys_access((const char *)r->rdi, (int)r->rsi);
  case 22: {
    int fds[2];
    int64_t ret = sys_pipe(fds);
    if (ret == 0) {
      memcpy((void *)r->rdi, fds, 8);
    }
    return ret;
  }
  case 32:
    return sys_dupfd((int)r->rdi);
  case 33:
    return sys_dup2((int)r->rdi, (int)r->rsi);
  case 35:
    return sys_nanosleep((const struct timespec *)r->rdi,
                         (struct timespec *)r->rsi);
  case 39:
    return sys_getpid();
  case 41:
    return sys_socket((int)r->rdi, (int)r->rsi, (int)r->rdx);
  case 42:
    return sys_connect((int)r->rdi, (const void *)r->rsi, (int)r->rdx);
  case 43:
    return sys_accept((int)r->rdi, (void *)r->rsi, (int *)r->rdx);
  case 44:
    return sys_sendto((int)r->rdi, (const void *)r->rsi, (size_t)r->rdx,
                      (int)r->r10, (const void *)r->r8, (int)r->r9);
  case 45:
    return sys_recvfrom((int)r->rdi, (void *)r->rsi, (size_t)r->rdx,
                        (int)r->r10, (void *)r->r8, (int *)r->r9);
  case 46:
    return sys_sendmsg((int)r->rdi, (const void *)r->rsi, (int)r->rdx);
  case 47:
    return sys_recvmsg((int)r->rdi, (void *)r->rsi, (int)r->rdx);
  case 299:
    return sys_recvmmsg((int)r->rdi, (void *)r->rsi, (unsigned int)r->rdx,
                        (int)r->r10, (const void *)r->r8);
  case 307:
    return sys_sendmmsg((int)r->rdi, (void *)r->rsi, (unsigned int)r->rdx,
                        (int)r->r10);
  case 48:
    return sys_shutdown((int)r->rdi, (int)r->rsi);
  case 49:
    return sys_bind((int)r->rdi, (const void *)r->rsi, (int)r->rdx);
  case 50:
    return sys_listen((int)r->rdi, (int)r->rsi);
  case 51:
    return sys_getsockname((int)r->rdi, (void *)r->rsi, (int *)r->rdx);
  case 52:
    return sys_getpeername((int)r->rdi, (void *)r->rsi, (int *)r->rdx);
  case 54:
    return sys_setsockopt((int)r->rdi, (int)r->rsi, (int)r->rdx,
                          (const void *)r->r10, (int)r->r8);
  case 55:
    return sys_getsockopt((int)r->rdi, (int)r->rsi, (int)r->rdx,
                          (void *)r->r10, (int *)r->r8);
  case 288:
    return sys_accept4((int)r->rdi, (void *)r->rsi, (int *)r->rdx,
                       (int)r->r10);
  case 59: {
    int rc = execve((const char *)r->rdi, (char *const *)r->rsi,
                    (char *const *)r->rdx);
    if (rc == 0) {
      for (;;)
        yield();
    }
    return rc;
  }
  case 60:
    return sys_exit((int)r->rdi);
  case 61: {
    int *status = (int *)r->rsi;
    struct rusage *ru = (struct rusage *)r->r10;
    if (status && !access_ok(status, sizeof(int)))
      return -EFAULT;
    if (ru && !access_ok(ru, sizeof(struct rusage)))
      return -EFAULT;
    uint64_t ut = 0, st = 0;
    int rc = wait4((int)r->rdi, status, (int)r->rdx, &ut, &st);
    if (rc > 0 && ru) {
      struct rusage k;
      memset(&k, 0, sizeof k);
      uint64_t hz = CONFIG_SCHED_HZ ? CONFIG_SCHED_HZ : 100;
      uint64_t ut_ns = ut * (1000000000ULL / hz);
      uint64_t st_ns = st * (1000000000ULL / hz);
      k.ru_utime_tv_sec = ut_ns / 1000000000ULL;
      k.ru_utime_tv_usec = (ut_ns % 1000000000ULL) / 1000ULL;
      k.ru_stime_tv_sec = st_ns / 1000000000ULL;
      k.ru_stime_tv_usec = (st_ns % 1000000000ULL) / 1000ULL;
      memcpy(ru, &k, sizeof k);
    }
    return rc;
  }
  case 62:
    return sys_kill((int)r->rdi, (int)r->rsi);
  case 63:
    return sys_uname((struct utsname *)r->rdi);
  case 72:
    return sys_fcntl((int)r->rdi, (int)r->rsi, r->rdx);
  case 73:
    return sys_flock((int)r->rdi, (int)r->rsi);
  case 79:
    return sys_getcwd((char *)r->rdi, r->rsi);
  case 80:
    return sys_chdir((const char *)r->rdi);
  case 82:
    return sys_rename((const char *)r->rdi, (const char *)r->rsi);
  case 86:
    return sys_link((const char *)r->rdi, (const char *)r->rsi);
  case 264:
    return sys_renameat((int)r->rdi, (const char *)r->rsi, (int)r->rdx, (const char *)r->r10);
  case 316:
    return sys_renameat2((int)r->rdi, (const char *)r->rsi, (int)r->rdx, (const char *)r->r10, (unsigned int)r->r8);
  case 89:
    return sys_readlink((const char *)r->rdi, (char *)r->rsi, r->rdx);
  case 267:
    return sys_readlinkat((int)r->rdi, (const char *)r->rsi,
                          (char *)r->rdx, r->r10);
  case 96:
    return sys_gettimeofday((struct timeval *)r->rdi, (void *)r->rsi);
  case 97:
    return 0;
  case 98:
    return sys_getrusage((int)r->rdi, (struct rusage *)r->rsi);
  case 99:
    return sys_sysinfo((void *)r->rdi);
  case 100:
    return sys_times((struct tms *)r->rdi);
  case 102:
    return sys_getuid();
  case 103:
    return sys_syslog((int)r->rdi, (char *)r->rsi, (int)r->rdx);
  case 104:
    return sys_getgid();
  case 105:
    return sys_setuid((uint32_t)r->rdi);
  case 106:
    return sys_setgid((uint32_t)r->rdi);
  case 107:
    return sys_geteuid();
  case 108:
    return sys_getegid();
  case 113:
    return sys_setreuid((uint32_t)r->rdi, (uint32_t)r->rsi);
  case 114:
    return sys_setregid((uint32_t)r->rdi, (uint32_t)r->rsi);
  case 117:
    return sys_setresuid((uint32_t)r->rdi, (uint32_t)r->rsi, (uint32_t)r->rdx);
  case 118:
    return sys_getresuid((uint32_t *)r->rdi, (uint32_t *)r->rsi, (uint32_t *)r->rdx);
  case 119:
    return sys_setresgid((uint32_t)r->rdi, (uint32_t)r->rsi, (uint32_t)r->rdx);
  case 120:
    return sys_getresgid((uint32_t *)r->rdi, (uint32_t *)r->rsi, (uint32_t *)r->rdx);
  case 161:
    return sys_chroot((const char *)r->rdi);
  case 110:
    return sys_getppid();
  case 112:
    return sys_setsid();
  case 121:
    return sys_getpgid((int)r->rdi);
  case 124:
    return sys_getsid((int)r->rdi);
  case 125:
  case 126:
    return 0;
  case 131:
    return sys_sigaltstack((const void *)r->rdi, (void *)r->rsi);
  case 158:
    return sys_arch_prctl((int)r->rdi, r->rsi);
  case 165:
    return sys_mount((const char *)r->rdi, (const char *)r->rsi,
                     (const char *)r->rdx);
  case 166:
    return sys_umount((const char *)r->rdi);
  case 169:
    return sys_reboot((int)r->rdi, (int)r->rsi, (int)r->rdx, (void *)r->r10);
  case 186:
    return sys_gettid();
  case 218: {
    int tid = current ? current->pid : 1;
    if (current)
      current->clear_child_tid = r->rdi;
    return tid;
  }
  case 221:
    return 0;
  case 228:
    return sys_clock_gettime((int)r->rdi, (struct timespec *)r->rsi);
  case 231:
    return sys_exit_group((int)r->rdi);
  case 200:
    return sys_tkill_nr((int)r->rdi, (int)r->rsi);
  case 234:
    return sys_tgkill_nr((int)r->rdi, (int)r->rsi, (int)r->rdx);
  case 257: {
    int64_t ret =
        sys_openat((int)r->rdi, (const char *)r->rsi, (int)r->rdx, (int)r->r10);
    return ret;
  }
  case 273:
    return 0;
  case 284:
    return sys_eventfd((unsigned int)r->rdi);
  case 290:
    return sys_eventfd2((unsigned int)r->rdi, (int)r->rsi);
  case 292:
    return sys_dup2((int)r->rdi, (int)r->rsi);
  case 293: {
    int fds[2];
    int64_t ret = sys_pipe(fds);
    if (ret == 0) {
      memcpy((void *)r->rdi, fds, 8);
    }
    return ret;
  }
  case 302:
    return 0;
  case 318:
    return sys_getrandom((void *)r->rdi, r->rsi, (unsigned)r->rdx);
  case 439:
    return sys_faccessat((int)r->rdi, (const char *)r->rsi, (int)r->rdx, (int)r->r10);
  default: {
#ifdef CONFIG_DEBUG_SYSCALL
    static int64_t last = -1;
    if ((int64_t)r->rax != last) {
      last = r->rax;
      con_puts("[sys?] ");
      put_u64(r->rax);
      con_puts("\n");
    }
#endif
    return -ENOSYS;
  }
  }
}

void syscall_init(void) {
  mmap_locks_init();
  fd_locks_init();
  wrmsr(MSR_EFER, rdmsr(MSR_EFER) | EFER_SCE);
  wrmsr(MSR_STAR, ((uint64_t)0x08 << 32) | ((uint64_t)0x18 << 48));
  wrmsr(MSR_LSTAR, (uint64_t)syscall_entry);
  wrmsr(MSR_FMASK, 0x200);
}
void syscall_selftest(void) {
  struct pt_regs r;
  memset(&r, 0, sizeof(r));
  const char *m = "hello from Linux ABI syscall\n";
  r.rax = 1;
  r.rdi = 1;
  r.rsi = (uint64_t)m;
  r.rdx = strlen(m);
  syscall_dispatch(&r);
  struct utsname u;
  r.rax = 63;
  r.rdi = (uint64_t)&u;
  syscall_dispatch(&r);
  con_puts("[OK] uname: ");
  con_puts(u.sysname);
  con_puts(" ");
  con_puts(u.machine);
  con_puts("\n");
}
