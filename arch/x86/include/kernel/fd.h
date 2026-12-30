#ifndef _KERNEL_FD_H
#define _KERNEL_FD_H

#include <kernel/types.h>
#include <kernel/fs.h>
#include <kernel/proc.h>

#define MAXFD 64
#define O_NONBLOCK 0x800
#define O_CLOEXEC  02000000

struct flock_state;

struct fdent {
  int used;
  struct fs_file f;
  char path[128];
  int dir_idx;
  int flags;
  struct flock_state *flock;
};

extern struct fdent fdtables[MAX_PROCS][MAXFD];
extern int64_t sys_closefd(int fd);
extern void close_cloexec_fds(int pid);
spinlock_t *fd_lock_of(int pid);
void fd_locks_init(void);

#endif
