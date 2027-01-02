#include <kernel/fs.h>
#include <kernel/string.h>
#include <kernel/kmalloc.h>
#include <kernel/proc.h>
#include <kernel/console.h>
#include <kernel/syscall.h>
#include <kernel/fd.h>
#include <kernel/pmm.h>
#include <kernel/klog.h>

extern uint64_t timer_ticks;
extern int proc_get_task_fd_path(int pid, int fd, char *buf, size_t sz);
extern int proc_get_task_cwd(int pid, char *buf, size_t sz);

struct pbuf { char *data; size_t size; int kind; };

struct proc_task_info {
    uint32_t pid;
    uint32_t tgid;
    uint32_t ppid;
    uint32_t threads;
    uint8_t state;
    uint32_t uid;
    uint32_t gid;
    uint32_t euid;
    uint32_t egid;
    uint32_t suid;
    uint32_t sgid;
    int pgrp;
    int sid;
    int nice;
    uint64_t utime;
    uint64_t stime;
    uint64_t cutime;
    uint64_t cstime;
    char name[16];
    char root[256];
    char exe[256];
};

static void pstr(char *b, int *o, const char *s) { while (*s) b[(*o)++] = *s++; }
static void pdec(char *b, int *o, uint64_t v) {
    char t[21]; int i = 0;
    if (!v) t[i++] = '0';
    while (v) { t[i++] = '0' + v % 10; v /= 10; }
    while (i) b[(*o)++] = t[--i];
}
static void psdec(char *b, int *o, int64_t v) {
    if (v < 0) {
        b[(*o)++] = '-';
        pdec(b, o, (uint64_t)(-v));
    } else {
        pdec(b, o, (uint64_t)v);
    }
}

static char state_char(uint8_t st) {
    switch (st) {
    case T_RUN:
    case T_READY: return 'R';
    case T_ZOMBIE: return 'Z';
    case T_BLOCKED: return 'S';
    case T_DEAD: return 'X';
    default: return 'S';
    }
}

static const char *state_text(uint8_t st) {
    switch (st) {
    case T_RUN: return "running";
    case T_READY: return "running";
    case T_ZOMBIE: return "zombie";
    case T_BLOCKED: return "sleeping";
    case T_DEAD: return "dead";
    default: return "sleeping";
    }
}

static int task_snapshot(int pid, struct proc_task_info *out) {
    if (!current || pid <= 0 || !out) return 0;
    uint64_t flags;
    int found = 0;
    spin_lock_irqsave(&sched_lock, &flags);
    struct task *t = current;
    do {
        if ((int)t->pid == pid) {
            memset(out, 0, sizeof(*out));
            out->pid = t->pid;
            out->tgid = t->tgid;
            out->ppid = t->parent ? t->parent->pid : 0;
            out->state = t->state;
            strncpy(out->name, t->name, sizeof(out->name));
            out->name[sizeof(out->name) - 1] = '\0';
            strncpy(out->root, t->root, sizeof(out->root));
            out->root[sizeof(out->root) - 1] = '\0';
            if (!out->root[0])
                strcpy(out->root, "/");
            strncpy(out->exe, t->exe, sizeof(out->exe));
            out->exe[sizeof(out->exe) - 1] = '\0';
            out->uid = t->uid;
            out->gid = t->gid;
            out->euid = t->euid;
            out->egid = t->egid;
            out->suid = t->suid;
            out->sgid = t->sgid;
            out->pgrp = t->pgrp;
            out->sid = t->sid;
            out->nice = t->nice;
            out->utime = t->utime_ticks;
            out->stime = t->stime_ticks;
            out->cutime = t->child_utime_ticks;
            out->cstime = t->child_stime_ticks;
            out->threads = 0;
            struct task *u = current;
            do {
                if (u->tgid == t->tgid)
                    out->threads++;
                u = u->next;
            } while (u != current);
            found = 1;
            break;
        }
        t = t->next;
    } while (t != current);
    spin_unlock_irqrestore(&sched_lock, flags);
    return found;
}

static const char *static_names[] = {"meminfo", "uptime", "version", "cpuinfo", "tasks", "mounts", "kmsg"};
#define STATIC_COUNT 7
#define STATIC_KMSG 6

static void gen_static(int idx, char *b, int *o) {
    switch (idx) {
    case 0: {
        uint64_t tot, fr;
        pmm_stats(&tot, &fr);
        pstr(b, o, "MemTotal:       ");
        pdec(b, o, tot * 4);
        pstr(b, o, " kB\nMemFree:        ");
        pdec(b, o, fr * 4);
        pstr(b, o, " kB\nPMMCheck:       ");
        pstr(b, o, pmm_check_invariants() ? "ok\n" : "fail\n");
        break;
    }
    case 1: pdec(b, o, timer_ticks / 100); pstr(b, o, ".00 0.00 0\n"); break;
    case 2: pstr(b, o, "Copper kernel 0.1.0 x86_64\n"); break;
    case 3: pstr(b, o, "processor : 0\nvendor_id : GenuineKernel\nmodel name : Copper x86_64\n"); break;
    case 4: {
        if (!current) {
            pstr(b, o, "(no tasks yet)\n");
            break;
        }
        uint64_t flags;
        spin_lock_irqsave(&sched_lock, &flags);
        struct task *t = current;
        struct task *s = t;
        int count = 0;
        do {
            if (count++ > MAX_PROCS) break;
            if (!t->next || (uint64_t)t->next < 0x100000) break;
            if (t->pid != 0) {
                pdec(b, o, t->pid);
                pstr(b, o, " ");
                pstr(b, o, t->name);
                pstr(b, o, "\n");
            }
            t = t->next;
        } while (t != s);
        spin_unlock_irqrestore(&sched_lock, flags);
        break;
    }
    case 5: {
        extern int vfs_get_mount(int, char *, int, char *, int);
        char path[256], name[32];
        for (int i = 0; i < 16; i++) {
            if (vfs_get_mount(i, path, sizeof(path), name, sizeof(name)) == 0) {
                pstr(b, o, "none "); pstr(b, o, path); pstr(b, o, " "); pstr(b, o, name); pstr(b, o, " rw 0 0\n");
            }
        }
        break;
    }
    }
}

static int parse_path(const char *path, int *pid_out, int *fd_out) {
    if (strcmp(path, "/") == 0 || strcmp(path, "/proc") == 0 || strcmp(path, "proc") == 0) return 0;

    const char *p = path;
    if (*p == '/') p++;
    if (strncmp(p, "proc/", 5) == 0) p += 5;
    else if (strcmp(p, "proc") == 0) return 0;

    int is_self = 0;
    if (strncmp(p, "self", 4) == 0 && (p[4] == '/' || p[4] == 0)) {
        *pid_out = current ? current->pid : 0;
        p += 4;
        is_self = 1;
        if (*p == '/') p++;
    } else if (strncmp(p, "thread-self", 11) == 0 && (p[11] == '/' || p[11] == 0)) {
        *pid_out = current ? current->pid : 0;
        p += 11;
        is_self = 1;
        if (*p == '/') p++;
    }

    if (*p == 0) return 1;

    if (!is_self) {
        int pid = 0;
        int parsed = 0;
        while (*p >= '0' && *p <= '9') {
            pid = pid * 10 + (*p - '0');
            p++;
            parsed = 1;
            if (pid > 100000000) return -1;
        }
        if (!parsed) {
            for (int i = 0; i < STATIC_COUNT; i++) {
                if (strcmp(p, static_names[i]) == 0) {
                    *pid_out = i;
                    return 3;
                }
            }
            return -1;
        }
        *pid_out = pid;
        if (*p == 0) return 1;
        if (*p == '/') p++;
        if (*p == 0) return 1;
    }

    if (strncmp(p, "fd", 2) == 0) {
        p += 2;
        if (*p == 0) return 2;
        if (*p == '/') {
            p++;
            int fd = 0;
            int parsed = 0;
            while (*p >= '0' && *p <= '9') { fd = fd * 10 + (*p - '0'); p++; parsed = 1; }
            if (parsed && *p == 0) {
                *fd_out = fd;
                return 4;
            }
        }
        return -1;
    }

    if (strcmp(p, "status") == 0) return 5;
    if (strcmp(p, "cmdline") == 0) return 6;
    if (strcmp(p, "cwd") == 0) return 7;
    if (strcmp(p, "exe") == 0) return 8;
    if (strcmp(p, "root") == 0) return 9;
    if (strcmp(p, "comm") == 0) return 10;
    if (strcmp(p, "stat") == 0) return 11;

    return -1;
}

static uint64_t proc_ino(int type, int pid, int fd) {
    if (type == 0) return 1;
    if (type == 3) return 2 + (uint64_t)pid;
    uint64_t base = (uint64_t)(uint32_t)pid << 32;
    switch (type) {
    case 1: return base | 0x100;
    case 2: return base | 0x200;
    case 4: return base | 0x10000 | (uint32_t)fd;
    case 5: return base | 0x301;
    case 6: return base | 0x302;
    case 7: return base | 0x303;
    case 8: return base | 0x304;
    case 9: return base | 0x305;
    case 10: return base | 0x306;
    case 11: return base | 0x307;
    default: return base | 0xfff;
    }
}

static int proc_open(void *sb, const char *path, struct fs_file *f) {
    (void)sb;
    int pid = 0, fd = 0;
    int type = parse_path(path, &pid, &fd);
    if (type < 0) return -ENOENT;
    f->ino = proc_ino(type, pid, fd);

    if (type == 0) {
        f->mode = 0040555;
        f->size = 0;
        f->pos = 0;
        f->priv = NULL;
        return 0;
    }

    if (type == 3) {
        if (pid == STATIC_KMSG) {
            struct pbuf *pb = kmalloc(sizeof(*pb));
            if (!pb) return -ENOMEM;
            pb->data = NULL;
            pb->size = 0;
            pb->kind = 1;
            f->priv = pb;
            f->size = 0;
            f->pos = 0;
            f->mode = 0100444;
            return 0;
        }
        char *b = kmalloc(1024);
        int o = 0;
        struct pbuf *pb = kmalloc(sizeof(*pb));
        if (!b || !pb) {
            if (b) kfree(b);
            if (pb) kfree(pb);
            return -ENOMEM;
        }
        gen_static(pid, b, &o);
        pb->data = b; pb->size = o; pb->kind = 0;
        f->priv = pb; f->size = o; f->pos = 0;
        f->mode = 0100444;
        return 0;
    }

    struct proc_task_info ti;
    if (!task_snapshot(pid, &ti)) return -ENOENT;

    if (type == 1 || type == 2) {
        f->mode = 0040555;
        f->size = 0;
        f->pos = 0;
        f->priv = NULL;
        return 0;
    }

    if (type == 4 || type == 7 || type == 8 || type == 9) {
        if (type == 4) {
            char tmp[128];
            if (proc_get_task_fd_path(ti.tgid, fd, tmp, sizeof(tmp)) != 0)
                return -ENOENT;
        }
        f->mode = 0120777;
        f->size = 0;
        f->pos = 0;
        f->priv = NULL;
        return 0;
    }

    char *b = kmalloc(1024);
    int o = 0;
    struct pbuf *pb = kmalloc(sizeof(*pb));
    if (!b || !pb) {
        if (b) kfree(b);
        if (pb) kfree(pb);
        return -ENOMEM;
    }

    if (type == 5) {
        pstr(b, &o, "Name:\t"); pstr(b, &o, ti.name); pstr(b, &o, "\n");
        pstr(b, &o, "State:\t"); b[o++] = state_char(ti.state);
        pstr(b, &o, " ("); pstr(b, &o, state_text(ti.state)); pstr(b, &o, ")\n");
        pstr(b, &o, "Tgid:\t"); pdec(b, &o, ti.tgid); pstr(b, &o, "\n");
        pstr(b, &o, "Pid:\t"); pdec(b, &o, ti.pid); pstr(b, &o, "\n");
        pstr(b, &o, "PPid:\t"); pdec(b, &o, ti.ppid); pstr(b, &o, "\n");
        pstr(b, &o, "Uid:\t"); pdec(b, &o, ti.uid); pstr(b, &o, "\t");
        pdec(b, &o, ti.euid); pstr(b, &o, "\t");
        pdec(b, &o, ti.suid); pstr(b, &o, "\t");
        pdec(b, &o, ti.uid); pstr(b, &o, "\n");
        pstr(b, &o, "Gid:\t"); pdec(b, &o, ti.gid); pstr(b, &o, "\t");
        pdec(b, &o, ti.egid); pstr(b, &o, "\t");
        pdec(b, &o, ti.sgid); pstr(b, &o, "\t");
        pdec(b, &o, ti.gid); pstr(b, &o, "\n");
        pstr(b, &o, "Threads:\t"); pdec(b, &o, ti.threads); pstr(b, &o, "\n");
        pstr(b, &o, "VmSize:\t0 kB\nVmRSS:\t0 kB\n");
    } else if (type == 6) {
        pstr(b, &o, ti.name);
        b[o++] = '\0';
    } else if (type == 10) {
        pstr(b, &o, ti.name);
        pstr(b, &o, "\n");
    } else if (type == 11) {
        pdec(b, &o, ti.pid); pstr(b, &o, " ("); pstr(b, &o, ti.name); pstr(b, &o, ") ");
        b[o++] = state_char(ti.state);
        pstr(b, &o, " ");
        pdec(b, &o, ti.ppid); pstr(b, &o, " ");
        pdec(b, &o, (uint64_t)(ti.pgrp > 0 ? ti.pgrp : 0));
        pstr(b, &o, " ");
        pdec(b, &o, (uint64_t)(ti.sid > 0 ? ti.sid : 0));
        pstr(b, &o, " 0 0 0 0 0 0 0 ");
        pdec(b, &o, ti.utime); pstr(b, &o, " ");
        pdec(b, &o, ti.stime); pstr(b, &o, " ");
        pdec(b, &o, ti.cutime); pstr(b, &o, " ");
        pdec(b, &o, ti.cstime);
        pstr(b, &o, " ");
        psdec(b, &o, 20 + ti.nice);
        pstr(b, &o, " ");
        psdec(b, &o, ti.nice);
        pstr(b, &o, " ");
        pdec(b, &o, ti.threads);
        pstr(b, &o, " 0 0 0 0\n");
    } else {
        kfree(b); kfree(pb);
        return -ENOENT;
    }

    pb->data = b; pb->size = o; pb->kind = 0;
    f->priv = pb; f->size = o; f->pos = 0;
    f->mode = 0100444;
    return 0;
}

static int64_t proc_read(struct fs_file *f, void *out, size_t len) {
    if (!f->priv) return 0;
    struct pbuf *pb = f->priv;
    if (pb->kind == 1)
        return klog_read(&f->pos, out, len, 0);
    uint8_t *o = out; size_t d = 0;
    while (d < len && f->pos < pb->size) o[d++] = pb->data[f->pos++];
    return d;
}

static int proc_close(struct fs_file *f) {
    if (f->priv) {
        struct pbuf *pb = f->priv;
        if (pb->data) kfree(pb->data);
        kfree(pb);
        f->priv = NULL;
    }
    return 0;
}

static int proc_readdir(void *sb, const char *path, int idx, struct fs_dirent *out) {
    (void)sb;
    memset(out, 0, sizeof(*out));
    int pid = 0, fd = 0;
    int type = parse_path(path, &pid, &fd);

    if (type < 0) return -1;

    if (type == 0) {
        if (idx < STATIC_COUNT) {
            strcpy(out->name, static_names[idx]);
            out->is_dir = 0;
            out->mode = 0100444;
            return 0;
        }
        idx -= STATIC_COUNT;
        if (idx == 0) {
            strcpy(out->name, "self");
            out->is_dir = 1;
            out->mode = 0040555;
            return 0;
        }
        idx--;
        if (idx == 0) {
            strcpy(out->name, "thread-self");
            out->is_dir = 1;
            out->mode = 0040555;
            return 0;
        }
        idx--;

        uint64_t flags;
        spin_lock_irqsave(&sched_lock, &flags);
        struct task *t = current;
        int count = 0;
        int found = -1;
        if (t) {
            do {
                if (t->pid != 0 && t->tgid == t->pid) {
                    if (count == idx) {
                        char tmp[16]; int o = 0; pdec(tmp, &o, t->pid); tmp[o] = 0;
                        strcpy(out->name, tmp);
                        out->is_dir = 1;
                        out->mode = 0040555;
                        found = 0;
                        break;
                    }
                    count++;
                }
                t = t->next;
            } while (t != current);
        }
        spin_unlock_irqrestore(&sched_lock, flags);
        return found;
    }

    if (type == 1) {
        struct proc_task_info ti;
        if (!task_snapshot(pid, &ti)) return -1;
        static const char *files[] = {"status", "stat", "comm", "cmdline", "cwd", "exe", "root", "fd"};
        static const uint32_t modes[] = {0100444, 0100444, 0100444, 0100444, 0120777, 0120777, 0120777, 0040555};
        static const int dirs[] = {0, 0, 0, 0, 0, 0, 0, 1};
        if (idx < 0 || idx >= 8) return -1;
        strcpy(out->name, files[idx]);
        out->is_dir = dirs[idx];
        out->mode = modes[idx];
        return 0;
    }

    if (type == 2) {
        struct proc_task_info ti;
        if (!task_snapshot(pid, &ti)) return -1;
        char buf[128];
        int found = 0;
        for (int i = 0; i < MAXFD; i++) {
            if (proc_get_task_fd_path(ti.tgid, i, buf, sizeof(buf)) == 0) {
                if (found == idx) {
                    char tmp[16]; int o = 0; pdec(tmp, &o, i); tmp[o] = 0;
                    strcpy(out->name, tmp);
                    out->is_dir = 0;
                    out->mode = 0120777;
                    return 0;
                }
                found++;
            }
        }
        return -1;
    }

    return -1;
}

static int copy_link(const char *src, char *buf, size_t bufsz) {
    if (!buf || bufsz == 0) return -EINVAL;
    size_t len = strlen(src);
    if (len > bufsz) len = bufsz;
    memcpy(buf, src, len);
    return (int)len;
}

static int proc_readlink(void *sb, const char *path, char *buf, size_t bufsz) {
    (void)sb;
    int pid = 0, fd = 0;
    int type = parse_path(path, &pid, &fd);
    if (type < 0) return -EINVAL;

    const char *p = path;
    if (*p == '/') p++;
    if (strncmp(p, "proc/", 5) == 0) p += 5;
    if (strcmp(p, "self") == 0 || strcmp(p, "thread-self") == 0) {
        char tmp[16]; int o = 0; pdec(tmp, &o, current ? current->pid : 0); tmp[o] = 0;
        return copy_link(tmp, buf, bufsz);
    }
    if (type == 0 || type == 3)
        return -EINVAL;

    struct proc_task_info ti;
    if (!task_snapshot(pid, &ti)) return -ENOENT;

    if (type == 4) {
        char tmp[128];
        if (proc_get_task_fd_path(ti.tgid, fd, tmp, sizeof(tmp)) == 0)
            return copy_link(tmp, buf, bufsz);
        return -ENOENT;
    }
    if (type == 7) {
        char tmp[256];
        if (proc_get_task_cwd(ti.tgid, tmp, sizeof(tmp)) == 0)
            return copy_link(tmp, buf, bufsz);
        return -EINVAL;
    }
    if (type == 8) {
        if (ti.exe[0])
            return copy_link(ti.exe, buf, bufsz);
        return -EINVAL;
    }
    if (type == 9) {
        if (ti.root[0])
            return copy_link(ti.root, buf, bufsz);
        return -EINVAL;
    }
    return -EINVAL;
}

static int proc_mount(struct blkdev *d, void **sbp) { (void)d; *sbp = 0; return 0; }

static int proc_statfs(void *sb, struct kstatfs *out) {
    (void)sb;
    out->type = 0x9fa0;
    out->bsize = 4096;
    out->frsize = 4096;
    out->files = 1024;
    out->ffree = 1024;
    out->namelen = 255;
    return 0;
}

struct fs_ops proc_fs = {
    .name = "procfs",
    .mount = proc_mount,
    .open = proc_open,
    .read = proc_read,
    .close = proc_close,
    .readdir = proc_readdir,
    .readlink = proc_readlink,
    .statfs = proc_statfs
};
