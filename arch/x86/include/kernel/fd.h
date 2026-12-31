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
  int tcp_pcb;
  int sock_bound;
  int sock_listening;
  int sock_connected;
  uint32_t sock_peer_ip;
  uint16_t sock_peer_port;
  int sock_error;
  uint64_t sock_rcvtimeo_ns;
  uint64_t sock_sndtimeo_ns;
  int sock_reuseaddr;
  int sock_broadcast;
  int sock_keepalive;
  int sock_tcp_nodelay;
  int sock_tcp_fastopen;
  int sock_recvttl;
  int sock_timestamp;
  int sock_rcvbuf;
  int sock_sndbuf;
  int sock_ip_ttl;
  int sock_ip_tos;
  int sock_shut_rd;
  int sock_shut_wr;
};

extern struct fdent fdtables[MAX_PROCS][MAXFD];
extern int64_t sys_closefd(int fd);
extern void close_cloexec_fds(int pid);
spinlock_t *fd_lock_of(int pid);
void fd_locks_init(void);

#endif
