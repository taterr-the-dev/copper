#include <autoconf.h>
#include <kernel/console.h>
#include <kernel/fs.h>
#include <kernel/kmalloc.h>
#include <kernel/proc.h>
#include <kernel/string.h>
#include <kernel/syscall.h>
#include <kernel/types.h>
#include <kernel/fd.h>
#include <kernel/time.h>

#ifdef CONFIG_NET

extern int net_send_udp(uint32_t dst_ip, uint16_t src_port, uint16_t dst_port,
                        uint8_t *data, int len);
extern int net_send_icmp(uint32_t dst_ip, uint8_t *data, int len);
extern uint32_t my_ip;
extern void yield(void);
extern void put_u64(uint64_t v);
extern void net_poll_rx(void);

struct udp_packet {
  uint32_t src_ip;
  uint16_t src_port;
  uint16_t dst_port;
  int len;
  uint64_t rx_time_ns;
  uint8_t data[1500];
  struct udp_packet *next;
  int in_use;
};
extern struct udp_packet *net_recv_udp_peer(uint16_t port, uint32_t peer_ip,
                                            uint16_t peer_port, int connected);
extern int net_udp_pending_peer(uint16_t port, uint32_t peer_ip,
                                uint16_t peer_port, int connected);
extern void net_free_udp(struct udp_packet *p);

struct icmp_packet {
  uint32_t src_ip;
  uint16_t id;
  uint8_t ttl;
  int len;
  uint64_t rx_time_ns;
  uint8_t data[1500];
  struct icmp_packet *next;
  int in_use;
};
extern struct icmp_packet *net_recv_icmp_peer(uint16_t id, uint32_t peer_ip,
                                              int connected);
extern int net_icmp_pending_peer(uint16_t id, uint32_t peer_ip, int connected);
extern void net_free_icmp(struct icmp_packet *p);

struct sockaddr_in {
  uint16_t sin_family;
  uint16_t sin_port;
  uint32_t sin_addr;
  uint8_t sin_zero[8];
};

struct msghdr {
  void *msg_name;
  int msg_namelen;
  struct iovec *msg_iov;
  size_t msg_iovlen;
  void *msg_control;
  size_t msg_controllen;
  int msg_flags;
};

#define MSG_PEEK 0x02
#define MSG_CTRUNC 0x08
#define MSG_TRUNC 0x20
#define MSG_DONTWAIT 0x40
#define MSG_WAITALL 0x100
#define MSG_ERRQUEUE 0x2000
#define MSG_NOSIGNAL 0x4000
#define MSG_WAITFORONE 0x10000

#define POLLIN 0x001
#define POLLOUT 0x004
#define POLLERR 0x008
#define POLLHUP 0x010

#define SOCK_STREAM 1
#define SOCK_DGRAM 2
#define SOCK_RAW 3
#define SOCK_NONBLOCK 0x800
#define SOCK_CLOEXEC 0x80000

#define SOL_SOCKET 1
#define SO_REUSEADDR 2
#define SO_TYPE 3
#define SO_ERROR 4
#define SO_BROADCAST 6
#define SO_SNDBUF 7
#define SO_RCVBUF 8
#define SO_KEEPALIVE 9
#define SO_RCVTIMEO 20
#define SO_TIMESTAMP 29
#define SO_TIMESTAMP_NEW 63
#define SO_SNDTIMEO 21
#define SO_ACCEPTCONN 30
#define SCM_TIMESTAMP 29
#define SO_PROTOCOL 38
#define SO_DOMAIN 39
#define SO_RCVTIMEO_NEW 66
#define SO_SNDTIMEO_NEW 67

#define IPPROTO_IP 0
#define IPPROTO_ICMP 1
#define IPPROTO_TCP 6
#define IPPROTO_UDP 17
#define IP_RETOPTS 7
#define IP_TOS 1
#define IP_TTL 2
#define IP_RECVTTL 12
#define TCP_NODELAY 1
#define TCP_FASTOPEN 23
#define TCP_FASTOPEN_CONNECT 30

extern struct fdent *fdtable_of(void);

extern int tcp_listen(uint16_t port);
extern int tcp_accept(int pcb_idx);
extern int tcp_read(int pcb_idx, void *buf, int len);
extern int tcp_read_ex(int pcb_idx, void *buf, int len, int nonblock,
                       uint64_t deadline_ns);
extern int tcp_write(int pcb_idx, void *buf, int len);
extern int tcp_shutdown(int pcb_idx, int how);
extern int tcp_local_port(int pcb_idx);
extern int tcp_peer(int pcb_idx, uint32_t *ip, uint16_t *port);
extern int tcp_readable(int pcb_idx);
extern int tcp_writable(int pcb_idx);
extern int tcp_get_status(int pcb_idx, int *state, int *err, int *rx_len,
                          int *used);
extern int tcp_take_error(int pcb_idx);
extern int tcp_peek_ex(int pcb_idx, void *buf, int len, int nonblock,
                      uint64_t deadline_ns);
extern int tcp_write_ex(int pcb_idx, void *buf, int len, int nonblock,
                        uint64_t deadline_ns);
extern int tcp_listen_readable(int pcb_idx);
extern void tcp_close(int pcb_idx);

static uint32_t icmp_next_id;
static uint32_t ephemeral_next = 49152;

struct sock_snap {
  int kind;
  int port;
  int nonblock;
  int connected;
  uint32_t peer_ip;
  uint16_t peer_port;
  uint64_t rcvtimeo_ns;
  uint64_t sndtimeo_ns;
  int error;
  int listening;
  int recvttl;
  int timestamp;
  int shut_rd;
  int shut_wr;
  int pcb;
};

struct recv_result {
  uint32_t src_ip;
  uint16_t src_port;
  uint8_t ttl;
  uint64_t timestamp_ns;
};

static uint16_t icmp_new_id(void) {
  uint32_t n = __atomic_fetch_add(&icmp_next_id, 1, __ATOMIC_RELAXED);
  return (uint16_t)(0x4000 | (n & 0x3FFF));
}

static int copy_to_iov(const struct iovec *iov, size_t iovcnt,
                       const uint8_t *data, int len) {
  int off = 0;
  for (size_t i = 0; i < iovcnt && off < len; i++) {
    size_t n = iov[i].iov_len;
    if (n > (size_t)(len - off))
      n = (size_t)(len - off);
    if (n)
      memcpy(iov[i].iov_base, data + off, n);
    off += (int)n;
  }
  return off;
}

static void fill_sockaddr(struct sockaddr_in *sa, uint32_t ip, uint16_t port) {
  if (!sa)
    return;
  memset(sa, 0, sizeof(*sa));
  sa->sin_family = 2;
  sa->sin_port = (port >> 8) | (port << 8);
  sa->sin_addr = ip;
}

static void fill_msghdr_name(struct msghdr *msg, uint32_t ip, uint16_t port) {
  if (!msg->msg_name) {
    msg->msg_namelen = 0;
    return;
  }
  if (msg->msg_namelen > 0) {
    struct sockaddr_in sa;
    fill_sockaddr(&sa, ip, port);
    int n = msg->msg_namelen < (int)sizeof(sa) ? msg->msg_namelen
                                              : (int)sizeof(sa);
    memcpy(msg->msg_name, &sa, n);
  }
  msg->msg_namelen = (int)sizeof(struct sockaddr_in);
}

static int path_kind(const char *path) {
  if (strncmp(path, "/net/udp/", 9) == 0)
    return 1;
  if (strncmp(path, "/net/icmp/", 10) == 0)
    return 2;
  if (strncmp(path, "/net/tcp/", 9) == 0)
    return 3;
  return 0;
}

static void port_to_str(char *buf, int port) {
  int i = 0;
  if (port == 0) {
    buf[i++] = '0';
    buf[i] = 0;
    return;
  }
  char tmp[10];
  int j = 0;
  while (port > 0) {
    tmp[j++] = '0' + (port % 10);
    port /= 10;
  }
  while (j > 0)
    buf[i++] = tmp[--j];
  buf[i] = 0;
}

static int str_to_port(const char *s) {
  int val = 0;
  while (*s >= '0' && *s <= '9') {
    val = val * 10 + (*s - '0');
    s++;
  }
  return val;
}

static int fd_snap(int fd, struct sock_snap *s) {
  if (fd < 0 || fd >= MAXFD)
    return -EBADF;
  int tgid = current ? current->tgid : 0;
  struct fdent *fdt = fdtable_of();
  uint64_t flags;
  spin_lock_irqsave(fd_lock_of(tgid), &flags);
  if (!fdt[fd].used) {
    spin_unlock_irqrestore(fd_lock_of(tgid), flags);
    return -EBADF;
  }
  int kind = path_kind(fdt[fd].path);
  if (!kind) {
    spin_unlock_irqrestore(fd_lock_of(tgid), flags);
    return -ENOTSOCK;
  }
  memset(s, 0, sizeof(*s));
  s->kind = kind;
  if (kind == 1)
    s->port = str_to_port(fdt[fd].path + 9);
  else if (kind == 2)
    s->port = str_to_port(fdt[fd].path + 10);
  else
    s->port = str_to_port(fdt[fd].path + 9);
  s->nonblock = (fdt[fd].flags & O_NONBLOCK) != 0;
  s->connected = fdt[fd].sock_connected;
  s->peer_ip = fdt[fd].sock_peer_ip;
  s->peer_port = fdt[fd].sock_peer_port;
  s->rcvtimeo_ns = fdt[fd].sock_rcvtimeo_ns;
  s->sndtimeo_ns = fdt[fd].sock_sndtimeo_ns;
  s->error = fdt[fd].sock_error;
  s->listening = fdt[fd].sock_listening;
  s->recvttl = fdt[fd].sock_recvttl;
  s->timestamp = fdt[fd].sock_timestamp;
  s->shut_rd = fdt[fd].sock_shut_rd;
  s->shut_wr = fdt[fd].sock_shut_wr;
  s->pcb = fdt[fd].tcp_pcb;
  spin_unlock_irqrestore(fd_lock_of(tgid), flags);
  return 0;
}

static void sock_init_entry(struct fdent *e, int flags) {
  memset(e, 0, sizeof(*e));
  e->used = 1;
  e->flags = flags;
  e->tcp_pcb = -1;
  e->sock_rcvbuf = 65536;
  e->sock_sndbuf = 65536;
  e->sock_ip_ttl = 64;
}

static int port_in_use_locked(struct fdent *fdt, const char *prefix,
                              uint16_t port) {
  char cand[32];
  size_t plen = strlen(prefix);
  strcpy(cand, prefix);
  port_to_str(cand + plen, port);
  for (int i = 0; i < MAXFD; i++) {
    if (fdt[i].used && strcmp(fdt[i].path, cand) == 0)
      return 1;
  }
  return 0;
}

static uint16_t alloc_ephemeral_locked(struct fdent *fdt, int kind) {
  const char *prefix = kind == 3 ? "/net/tcp/" : "/net/udp/";
  for (int tries = 0; tries < 16384; tries++) {
    uint32_t p = __atomic_fetch_add(&ephemeral_next, 1, __ATOMIC_RELAXED);
    if (p < 49152 || p > 65535)
      p = 49152 + (p % 16384);
    if (!port_in_use_locked(fdt, prefix, (uint16_t)p))
      return (uint16_t)p;
  }
  return 0;
}

static void update_port_path(struct fdent *e, int kind, uint16_t port) {
  const char *prefix = kind == 1 ? "/net/udp/"
                      : kind == 2 ? "/net/icmp/"
                                  : "/net/tcp/";
  memset(e->path, 0, sizeof(e->path));
  strcpy(e->path, prefix);
  port_to_str(e->path + strlen(prefix), port);
}

int tcp_get_pcb(int fd) {
  if (fd < 0 || fd >= MAXFD)
    return -1;
  struct fdent *fdt = fdtable_of();
  if (!fdt[fd].used || path_kind(fdt[fd].path) != 3)
    return -1;
  return fdt[fd].tcp_pcb;
}

int net_socket_events(int fd) {
  struct sock_snap s;
  if (fd_snap(fd, &s) < 0)
    return 0;
  int ev = 0;
  if (s.kind == 1 || s.kind == 2) {
    if (s.shut_rd)
      ev |= POLLIN;
    else if (s.kind == 1) {
      if (net_udp_pending_peer((uint16_t)s.port, s.peer_ip, s.peer_port,
                               s.connected))
        ev |= POLLIN;
    } else {
      if (net_icmp_pending_peer((uint16_t)s.port, s.peer_ip, s.connected))
        ev |= POLLIN;
    }
    if (!s.shut_wr)
      ev |= POLLOUT;
    if (s.error)
      ev |= POLLERR;
    return ev;
  }
  if (s.kind != 3)
    return 0;
  if (s.shut_rd)
    ev |= POLLIN;
  if (s.error)
    ev |= POLLERR;
  if (s.pcb >= 0) {
    int state = 0, err = 0, rx_len = 0, used = 0;
    if (tcp_get_status(s.pcb, &state, &err, &rx_len, &used) == 0) {
      if (used && state == 1) {
        if (tcp_listen_readable(s.pcb))
          ev |= POLLIN;
      } else if (used) {
        if (rx_len > 0 || err || state == 4 || state == 6 || state == 0)
          ev |= POLLIN;
        if (!s.shut_wr && !err && (state == 3 || state == 4))
          ev |= POLLOUT;
        if (err)
          ev |= POLLERR;
        if (state == 6 || state == 0)
          ev |= POLLHUP;
      } else {
        ev |= POLLHUP;
      }
    }
  } else if (s.error) {
    ev |= POLLOUT | POLLHUP;
  }
  if (s.shut_wr)
    ev &= ~POLLOUT;
  return ev;
}

int net_socket_readable(int fd) {
  return (net_socket_events(fd) & (POLLIN | POLLERR | POLLHUP)) != 0;
}

int net_socket_writable(int fd) {
  return (net_socket_events(fd) & (POLLOUT | POLLERR)) != 0;
}

int64_t sys_setsockopt(int fd, int level, int optname, const void *optval,
                       int optlen) {
  if (fd < 0 || fd >= MAXFD)
    return -EBADF;
  int tgid = current ? current->tgid : 0;
  struct fdent *fdt = fdtable_of();
  uint64_t flags;
  spin_lock_irqsave(fd_lock_of(tgid), &flags);
  if (!fdt[fd].used) {
    spin_unlock_irqrestore(fd_lock_of(tgid), flags);
    return -EBADF;
  }
  struct fdent *e = &fdt[fd];
  int kind = path_kind(e->path);
  if (!kind) {
    spin_unlock_irqrestore(fd_lock_of(tgid), flags);
    return -ENOTSOCK;
  }
  int64_t ret = 0;
  if (level == SOL_SOCKET) {
    switch (optname) {
    case SO_RCVTIMEO:
    case SO_RCVTIMEO_NEW:
    case SO_SNDTIMEO:
    case SO_SNDTIMEO_NEW: {
      if (!optval || optlen < (int)sizeof(struct timeval)) {
        ret = !optval ? -EFAULT : -EINVAL;
        break;
      }
      struct timeval tv;
      memcpy(&tv, optval, sizeof(tv));
      if (tv.tv_sec < 0 || tv.tv_usec < 0 || tv.tv_usec >= 1000000) {
        ret = -EINVAL;
        break;
      }
      uint64_t ns = (uint64_t)tv.tv_sec * 1000000000ULL +
                    (uint64_t)tv.tv_usec * 1000ULL;
      if (optname == SO_RCVTIMEO || optname == SO_RCVTIMEO_NEW)
        e->sock_rcvtimeo_ns = ns;
      else
        e->sock_sndtimeo_ns = ns;
      break;
    }
    case SO_REUSEADDR:
    case SO_BROADCAST:
    case SO_KEEPALIVE:
    case SO_RCVBUF:
    case SO_SNDBUF:
    case SO_TIMESTAMP:
    case SO_TIMESTAMP_NEW: {
      if (!optval || optlen < (int)sizeof(int)) {
        ret = !optval ? -EFAULT : -EINVAL;
        break;
      }
      int v;
      memcpy(&v, optval, sizeof(v));
      if (optname == SO_REUSEADDR)
        e->sock_reuseaddr = v != 0;
      else if (optname == SO_BROADCAST)
        e->sock_broadcast = v != 0;
      else if (optname == SO_KEEPALIVE)
        e->sock_keepalive = v != 0;
      else if (optname == SO_TIMESTAMP || optname == SO_TIMESTAMP_NEW)
        e->sock_timestamp = v != 0;
      else if (optname == SO_RCVBUF)
        e->sock_rcvbuf = v;
      else
        e->sock_sndbuf = v;
      break;
    }
    default:
      ret = -ENOPROTOOPT;
      break;
    }
  } else if (level == IPPROTO_IP) {
    switch (optname) {
    case IP_RETOPTS:
      if (optlen > 0 && !optval) {
        ret = -EFAULT;
        break;
      }
      ret = 0;
      break;
    case IP_RECVTTL:
    case IP_TTL:
    case IP_TOS: {
      if (!optval || optlen < (int)sizeof(int)) {
        ret = !optval ? -EFAULT : -EINVAL;
        break;
      }
      int v;
      memcpy(&v, optval, sizeof(v));
      if (optname == IP_RECVTTL)
        e->sock_recvttl = v != 0;
      else if (optname == IP_TTL)
        e->sock_ip_ttl = v;
      else
        e->sock_ip_tos = v;
      break;
    }
    default:
      ret = -ENOPROTOOPT;
      break;
    }
  } else if (level == IPPROTO_TCP) {
    switch (optname) {
    case TCP_NODELAY:
    case TCP_FASTOPEN_CONNECT:
    case TCP_FASTOPEN: {
      if (!optval || optlen < (int)sizeof(int)) {
        ret = !optval ? -EFAULT : -EINVAL;
        break;
      }
      int v;
      memcpy(&v, optval, sizeof(v));
      if (optname == TCP_NODELAY)
        e->sock_tcp_nodelay = v != 0;
      else if (optname == TCP_FASTOPEN_CONNECT)
        e->sock_tcp_fastopen = v != 0;
      else
        e->sock_tcp_fastopen = v;
      break;
    }
    default:
      ret = -ENOPROTOOPT;
      break;
    }
  } else {
    ret = -ENOPROTOOPT;
  }
  spin_unlock_irqrestore(fd_lock_of(tgid), flags);
  return ret;
}

int64_t sys_socket(int domain, int type, int protocol) {
  if (domain != 2)
    return -EAFNOSUPPORT;
  int extra = type & (SOCK_NONBLOCK | SOCK_CLOEXEC);
  int base_type = type & ~(SOCK_NONBLOCK | SOCK_CLOEXEC);
  if (base_type != SOCK_STREAM && base_type != SOCK_DGRAM &&
      base_type != SOCK_RAW)
    return -ESOCKTNOSUPPORT;
  int kind;
  if (base_type == SOCK_STREAM) {
    if (protocol != 0 && protocol != IPPROTO_TCP)
      return -EPROTONOSUPPORT;
    kind = 3;
  } else if (base_type == SOCK_DGRAM) {
    if (protocol == IPPROTO_ICMP)
      kind = 2;
    else if (protocol == 0 || protocol == IPPROTO_UDP)
      kind = 1;
    else
      return -EPROTONOSUPPORT;
  } else {
    if (protocol != IPPROTO_ICMP)
      return -EPROTONOSUPPORT;
    kind = 2;
  }
  int fdflags = 0;
  if (extra & SOCK_NONBLOCK)
    fdflags |= O_NONBLOCK;
  if (extra & SOCK_CLOEXEC)
    fdflags |= O_CLOEXEC;

  int tgid = current ? current->tgid : 0;
  struct fdent *fdt = fdtable_of();
  uint64_t flags;
  spin_lock_irqsave(fd_lock_of(tgid), &flags);
  for (int i = 3; i < MAXFD; i++) {
    if (!fdt[i].used) {
      sock_init_entry(&fdt[i], fdflags);
      if (kind == 2)
        update_port_path(&fdt[i], 2, icmp_new_id());
      else if (kind == 1)
        strcpy(fdt[i].path, "/net/udp/0");
      else
        strcpy(fdt[i].path, "/net/tcp/0");
      spin_unlock_irqrestore(fd_lock_of(tgid), flags);
      return i;
    }
  }
  spin_unlock_irqrestore(fd_lock_of(tgid), flags);
  return -EMFILE;
}

int64_t sys_bind(int fd, const void *addr, int addrlen) {
  if (fd < 0 || fd >= MAXFD)
    return -EBADF;
  if (!addr)
    return -EFAULT;
  if (addrlen < (int)sizeof(struct sockaddr_in))
    return -EINVAL;
  struct sockaddr_in sin;
  memcpy(&sin, addr, sizeof(sin));
  if (sin.sin_family != 2)
    return -EAFNOSUPPORT;
  uint16_t port = (uint16_t)((sin.sin_port >> 8) | (sin.sin_port << 8));

  int tgid = current ? current->tgid : 0;
  struct fdent *fdt = fdtable_of();
  uint64_t flags;
  spin_lock_irqsave(fd_lock_of(tgid), &flags);
  if (!fdt[fd].used) {
    spin_unlock_irqrestore(fd_lock_of(tgid), flags);
    return -EBADF;
  }
  struct fdent *e = &fdt[fd];
  int kind = path_kind(e->path);
  if (!kind) {
    spin_unlock_irqrestore(fd_lock_of(tgid), flags);
    return -ENOTSOCK;
  }
  if (kind == 2) {
    if (port != 0)
      update_port_path(e, 2, port);
    e->sock_bound = 1;
  } else {
    if (e->sock_bound) {
      spin_unlock_irqrestore(fd_lock_of(tgid), flags);
      return -EINVAL;
    }
    if (port == 0)
      port = alloc_ephemeral_locked(fdt, kind);
    if (port == 0) {
      spin_unlock_irqrestore(fd_lock_of(tgid), flags);
      return -EADDRNOTAVAIL;
    }
    update_port_path(e, kind, port);
    e->sock_bound = 1;
  }
  spin_unlock_irqrestore(fd_lock_of(tgid), flags);
  return 0;
}

static int64_t tcp_send_fd(int fd, const void *buf, size_t len, int flags) {
  struct sock_snap s;
  int rc = fd_snap(fd, &s);
  if (rc < 0)
    return rc;
  if (s.kind != 3)
    return -ENOTSOCK;
  if (s.shut_wr)
    return -EPIPE;
  if (s.pcb < 0)
    return -ENOTCONN;
  if (len > 0x7FFFFFFFUL)
    return -EMSGSIZE;
  int nonblock = s.nonblock || (flags & MSG_DONTWAIT) != 0;
  uint64_t deadline = 0;
  if (!nonblock && s.sndtimeo_ns)
    deadline = clock_monotonic_ns() + s.sndtimeo_ns;
  return tcp_write_ex(s.pcb, (void *)buf, (int)len, nonblock, deadline);
}

static int64_t tcp_recv_snap(const struct sock_snap *s, void *buf, size_t len,
                             int flags, int has_deadline,
                             uint64_t deadline_override) {
  if (s->shut_rd)
    return 0;
  if (s->pcb < 0)
    return -ENOTCONN;
  if (flags & MSG_ERRQUEUE)
    return -EAGAIN;
  if (len > 0x7FFFFFFFUL)
    return -EMSGSIZE;
  if (len == 0)
    return 0;
  int nonblock = s->nonblock || (flags & MSG_DONTWAIT) != 0;
  uint64_t deadline = 0;
  if (has_deadline)
    deadline = deadline_override;
  else if (s->rcvtimeo_ns)
    deadline = clock_monotonic_ns() + s->rcvtimeo_ns;
  int peek = (flags & MSG_PEEK) != 0;
  int waitall = (flags & MSG_WAITALL) != 0;
  size_t done = 0;
  while (done < len) {
    int64_t ret;
    if (peek)
      ret = tcp_peek_ex(s->pcb, (uint8_t *)buf + done, (int)(len - done),
                        nonblock, deadline);
    else
      ret = tcp_read_ex(s->pcb, (uint8_t *)buf + done, (int)(len - done),
                        nonblock, deadline);
    if (ret < 0)
      return done ? (int64_t)done : ret;
    if (ret == 0)
      break;
    done += (size_t)ret;
    if (peek || !waitall)
      break;
  }
  return (int64_t)done;
}

int64_t sys_sendto(int fd, const void *buf, size_t len, int flags,
                   const void *dest_addr, int addrlen) {
  struct sock_snap s;
  int rc = fd_snap(fd, &s);
  if (rc < 0)
    return rc;
  if (s.kind == 3)
    return tcp_send_fd(fd, buf, len, flags);

  if (dest_addr) {
    if (addrlen < (int)sizeof(struct sockaddr_in))
      return -EINVAL;
    struct sockaddr_in da;
    memcpy(&da, dest_addr, sizeof(da));
    if (da.sin_family != 2)
      return -EAFNOSUPPORT;
    uint16_t dst_port = (uint16_t)((da.sin_port >> 8) | (da.sin_port << 8));
    uint32_t dst_ip = da.sin_addr;

    if (s.kind == 1) {
      if (len > 1458)
        return -EMSGSIZE;
      int port = s.port;
      if (port == 0) {
        int tgid = current ? current->tgid : 0;
        struct fdent *fdt = fdtable_of();
        uint64_t fl;
        spin_lock_irqsave(fd_lock_of(tgid), &fl);
        if (!fdt[fd].used || path_kind(fdt[fd].path) != 1) {
          spin_unlock_irqrestore(fd_lock_of(tgid), fl);
          return -EBADF;
        }
        port = str_to_port(fdt[fd].path + 9);
        if (port == 0) {
          port = alloc_ephemeral_locked(fdt, 1);
          if (port)
            update_port_path(&fdt[fd], 1, (uint16_t)port);
        }
        fdt[fd].sock_bound = 1;
        spin_unlock_irqrestore(fd_lock_of(tgid), fl);
        if (port == 0)
          return -EADDRNOTAVAIL;
      }
      int ret = net_send_udp(dst_ip, (uint16_t)port, dst_port, (uint8_t *)buf,
                             (int)len);
      return ret < 0 ? -EMSGSIZE : ret;
    }

    if (len < 8 || len > 1466)
      return -EINVAL;
    uint8_t tmp[1500];
    memcpy(tmp, buf, len);
    if (tmp[0] == 8 && tmp[1] == 0) {
      tmp[4] = (uint8_t)((s.port >> 8) & 0xFF);
      tmp[5] = (uint8_t)(s.port & 0xFF);
    }
    int ret = net_send_icmp(dst_ip, tmp, (int)len);
    return ret < 0 ? -EINVAL : ret;
  }

  if (!s.connected)
    return -EDESTADDRREQ;
  if (s.kind == 1) {
    if (s.shut_wr)
      return -EPIPE;
    if (len > 1458)
      return -EMSGSIZE;
    int port = s.port;
    if (port == 0) {
      int tgid = current ? current->tgid : 0;
      struct fdent *fdt = fdtable_of();
      uint64_t fl;
      spin_lock_irqsave(fd_lock_of(tgid), &fl);
      if (!fdt[fd].used || path_kind(fdt[fd].path) != 1) {
        spin_unlock_irqrestore(fd_lock_of(tgid), fl);
        return -EBADF;
      }
      port = str_to_port(fdt[fd].path + 9);
      if (port == 0) {
        port = alloc_ephemeral_locked(fdt, 1);
        if (port)
          update_port_path(&fdt[fd], 1, (uint16_t)port);
      }
      fdt[fd].sock_bound = 1;
      spin_unlock_irqrestore(fd_lock_of(tgid), fl);
      if (port == 0)
        return -EADDRNOTAVAIL;
    }
    int ret = net_send_udp(s.peer_ip, (uint16_t)port, s.peer_port,
                           (uint8_t *)buf, (int)len);
    return ret < 0 ? -EMSGSIZE : ret;
  }
  if (len < 8 || len > 1466)
    return -EINVAL;
  uint8_t tmp[1500];
  memcpy(tmp, buf, len);
  if (tmp[0] == 8 && tmp[1] == 0) {
    tmp[4] = (uint8_t)((s.port >> 8) & 0xFF);
    tmp[5] = (uint8_t)(s.port & 0xFF);
  }
  int ret = net_send_icmp(s.peer_ip, tmp, (int)len);
  return ret < 0 ? -EINVAL : ret;
}

static int64_t sock_recv_dgram(const struct sock_snap *s, void *buf, size_t len,
                               int flags, struct recv_result *res,
                               int has_deadline, uint64_t deadline_override) {
  int nonblock = s->nonblock || (flags & MSG_DONTWAIT) != 0;
  uint64_t deadline = 0;
  if (has_deadline)
    deadline = deadline_override;
  else if (s->rcvtimeo_ns)
    deadline = clock_monotonic_ns() + s->rcvtimeo_ns;
  for (;;) {
    net_poll_rx();
    if (s->shut_rd)
      return 0;
    if (s->kind == 1) {
      struct udp_packet *pkt = net_recv_udp_peer((uint16_t)s->port, s->peer_ip,
                                                 s->peer_port, s->connected);
      if (pkt) {
        size_t copy_len = pkt->len < (int)len ? (size_t)pkt->len : len;
        if (copy_len)
          memcpy(buf, pkt->data, copy_len);
        res->src_ip = pkt->src_ip;
        res->src_port = pkt->src_port;
        res->ttl = 0;
        res->timestamp_ns = pkt->rx_time_ns;
        net_free_udp(pkt);
        return (int64_t)copy_len;
      }
    } else {
      struct icmp_packet *pkt = net_recv_icmp_peer((uint16_t)s->port, s->peer_ip,
                                                   s->connected);
      if (pkt) {
        size_t copy_len = pkt->len < (int)len ? (size_t)pkt->len : len;
        if (copy_len)
          memcpy(buf, pkt->data, copy_len);
        res->src_ip = pkt->src_ip;
        res->src_port = 0;
        res->ttl = pkt->ttl;
        res->timestamp_ns = pkt->rx_time_ns;
        net_free_icmp(pkt);
        return (int64_t)copy_len;
      }
    }
    if (nonblock)
      return -EAGAIN;
    if (signal_interrupt())
      return -EINTR;
    if (deadline && clock_monotonic_ns() >= deadline)
      return -EAGAIN;
    yield();
  }
}

int64_t sys_recvfrom(int fd, void *buf, size_t len, int flags,
                     struct sockaddr_in *src_addr, int *addrlen) {
  struct sock_snap s;
  int rc = fd_snap(fd, &s);
  if (rc < 0)
    return rc;
  if (s.kind == 3) {
    int64_t ret = tcp_recv_snap(&s, buf, len, flags, 0, 0);
    if (ret >= 0) {
      fill_sockaddr(src_addr, s.peer_ip, s.peer_port);
      if (addrlen)
        *addrlen = (int)sizeof(struct sockaddr_in);
    }
    return ret;
  }
  struct recv_result res;
  memset(&res, 0, sizeof(res));
  int64_t ret = sock_recv_dgram(&s, buf, len, flags, &res, 0, 0);
  if (ret >= 0) {
    fill_sockaddr(src_addr, res.src_ip, res.src_port);
    if (addrlen)
      *addrlen = (int)sizeof(struct sockaddr_in);
  }
  return ret;
}

int64_t sys_listen(int fd, int backlog) {
  (void)backlog;
  if (fd < 0 || fd >= MAXFD)
    return -EBADF;
  int tgid = current ? current->tgid : 0;
  struct fdent *fdt = fdtable_of();
  uint64_t fl;
  spin_lock_irqsave(fd_lock_of(tgid), &fl);
  if (!fdt[fd].used) {
    spin_unlock_irqrestore(fd_lock_of(tgid), fl);
    return -EBADF;
  }
  if (path_kind(fdt[fd].path) != 3) {
    spin_unlock_irqrestore(fd_lock_of(tgid), fl);
    return -ENOTSOCK;
  }
  if (fdt[fd].sock_connected || fdt[fd].sock_listening) {
    spin_unlock_irqrestore(fd_lock_of(tgid), fl);
    return -EINVAL;
  }
  int port = str_to_port(fdt[fd].path + 9);
  if (port == 0) {
    port = alloc_ephemeral_locked(fdt, 3);
    if (port)
      update_port_path(&fdt[fd], 3, (uint16_t)port);
  }
  spin_unlock_irqrestore(fd_lock_of(tgid), fl);
  if (port == 0)
    return -EADDRNOTAVAIL;
  int pcb = tcp_listen((uint16_t)port);
  if (pcb < 0)
    return -EMFILE;
  spin_lock_irqsave(fd_lock_of(tgid), &fl);
  if (!fdt[fd].used || path_kind(fdt[fd].path) != 3) {
    spin_unlock_irqrestore(fd_lock_of(tgid), fl);
    return -EBADF;
  }
  fdt[fd].tcp_pcb = pcb;
  fdt[fd].sock_listening = 1;
  spin_unlock_irqrestore(fd_lock_of(tgid), fl);
  return 0;
}

int64_t sys_accept4(int fd, void *addr, int *addrlen, int flags) {
  if (flags & ~(SOCK_NONBLOCK | SOCK_CLOEXEC))
    return -EINVAL;
  if (addr && !addrlen)
    return -EFAULT;
  if (addrlen) {
    int cap = *addrlen;
    if (cap < 0)
      return -EINVAL;
  }
  if (fd < 0 || fd >= MAXFD)
    return -EBADF;
  int tgid = current ? current->tgid : 0;
  struct fdent *fdt = fdtable_of();
  uint64_t fl;
  spin_lock_irqsave(fd_lock_of(tgid), &fl);
  if (!fdt[fd].used) {
    spin_unlock_irqrestore(fd_lock_of(tgid), fl);
    return -EBADF;
  }
  if (path_kind(fdt[fd].path) != 3) {
    spin_unlock_irqrestore(fd_lock_of(tgid), fl);
    return -ENOTSOCK;
  }
  if (!fdt[fd].sock_listening) {
    spin_unlock_irqrestore(fd_lock_of(tgid), fl);
    return -EINVAL;
  }
  int listen_pcb = fdt[fd].tcp_pcb;
  int nonblock = (fdt[fd].flags & O_NONBLOCK) != 0;
  spin_unlock_irqrestore(fd_lock_of(tgid), fl);
  if (listen_pcb < 0)
    return -EINVAL;
  if (nonblock && !tcp_listen_readable(listen_pcb))
    return -EAGAIN;

  int pcb_idx = tcp_accept(listen_pcb);
  if (pcb_idx < 0)
    return pcb_idx;

  uint32_t peer_ip = 0;
  uint16_t peer_port = 0;
  tcp_peer(pcb_idx, &peer_ip, &peer_port);
  int lp = tcp_local_port(pcb_idx);
  int fdflags = 0;
  if (flags & SOCK_NONBLOCK)
    fdflags |= O_NONBLOCK;
  if (flags & SOCK_CLOEXEC)
    fdflags |= O_CLOEXEC;
  spin_lock_irqsave(fd_lock_of(tgid), &fl);
  for (int i = 3; i < MAXFD; i++) {
    if (!fdt[i].used) {
      sock_init_entry(&fdt[i], fdflags);
      update_port_path(&fdt[i], 3, (uint16_t)(lp > 0 ? lp : 0));
      fdt[i].tcp_pcb = pcb_idx;
      fdt[i].sock_bound = 1;
      fdt[i].sock_connected = 1;
      fdt[i].sock_peer_ip = peer_ip;
      fdt[i].sock_peer_port = peer_port;
      spin_unlock_irqrestore(fd_lock_of(tgid), fl);
      if (addr && addrlen) {
        struct sockaddr_in sa;
        fill_sockaddr(&sa, peer_ip, peer_port);
        int cap2 = *addrlen;
        if (cap2 < 0)
          cap2 = 0;
        int n = cap2 < (int)sizeof(sa) ? cap2 : (int)sizeof(sa);
        if (n > 0)
          memcpy(addr, &sa, n);
        *addrlen = (int)sizeof(sa);
      }
      return i;
    }
  }
  spin_unlock_irqrestore(fd_lock_of(tgid), fl);
  tcp_close(pcb_idx);
  return -EMFILE;
}

int64_t sys_accept(int fd, void *addr, int *addrlen) {
  return sys_accept4(fd, addr, addrlen, 0);
}

int64_t sys_tcp_read(int fd, void *buf, size_t len) {
  struct sock_snap s;
  int rc = fd_snap(fd, &s);
  if (rc < 0)
    return rc;
  if (s.kind != 3)
    return -ENOTSOCK;
  return tcp_recv_snap(&s, buf, len, 0, 0, 0);
}

int64_t sys_tcp_write(int fd, const void *buf, size_t len) {
  if (fd < 0 || fd >= MAXFD)
    return -EBADF;
  if (len > 0x7FFFFFFFUL)
    return -EINVAL;
  return tcp_send_fd(fd, buf, len, 0);
}

int64_t sys_connect(int fd, const void *addr, int addrlen) {
  if (fd < 0 || fd >= MAXFD)
    return -EBADF;
  if (!addr)
    return -EFAULT;
  if (addrlen < (int)sizeof(struct sockaddr_in))
    return -EINVAL;
  struct sockaddr_in sin;
  memcpy(&sin, addr, sizeof(sin));
  if (sin.sin_family != 2)
    return -EAFNOSUPPORT;
  uint32_t dst_ip = sin.sin_addr;
  uint16_t dst_port = (uint16_t)((sin.sin_port >> 8) | (sin.sin_port << 8));

  int tgid = current ? current->tgid : 0;
  struct fdent *fdt = fdtable_of();
  uint64_t fl;
  spin_lock_irqsave(fd_lock_of(tgid), &fl);
  if (!fdt[fd].used) {
    spin_unlock_irqrestore(fd_lock_of(tgid), fl);
    return -EBADF;
  }
  struct fdent *e = &fdt[fd];
  int kind = path_kind(e->path);
  if (!kind) {
    spin_unlock_irqrestore(fd_lock_of(tgid), fl);
    return -ENOTSOCK;
  }
  if (kind == 1 || kind == 2) {
    if (kind == 1 && str_to_port(e->path + 9) == 0) {
      int port = alloc_ephemeral_locked(fdt, 1);
      if (!port) {
        spin_unlock_irqrestore(fd_lock_of(tgid), fl);
        return -EADDRNOTAVAIL;
      }
      update_port_path(e, 1, (uint16_t)port);
      e->sock_bound = 1;
    }
    e->sock_connected = 1;
    e->sock_peer_ip = dst_ip;
    e->sock_peer_port = dst_port;
    e->sock_error = 0;
    spin_unlock_irqrestore(fd_lock_of(tgid), fl);
    return 0;
  }
  if (e->sock_listening) {
    spin_unlock_irqrestore(fd_lock_of(tgid), fl);
    return -EOPNOTSUPP;
  }
  if (e->sock_connected) {
    spin_unlock_irqrestore(fd_lock_of(tgid), fl);
    return -EISCONN;
  }
  int nonblock = (e->flags & O_NONBLOCK) != 0;
  int local_port = kind == 3 ? str_to_port(e->path + 9) : 0;
  spin_unlock_irqrestore(fd_lock_of(tgid), fl);

  extern int tcp_connect(uint32_t dst_ip, uint16_t dst_port,
                         uint16_t local_port);
  extern int tcp_wait_connect(int pcb_idx);
  int pcb_idx = tcp_connect(dst_ip, dst_port, (uint16_t)local_port);
  if (pcb_idx < 0)
    return pcb_idx;
  int lp = tcp_local_port(pcb_idx);
  spin_lock_irqsave(fd_lock_of(tgid), &fl);
  if (!fdt[fd].used) {
    spin_unlock_irqrestore(fd_lock_of(tgid), fl);
    tcp_close(pcb_idx);
    return -EBADF;
  }
  fdt[fd].tcp_pcb = pcb_idx;
  fdt[fd].sock_connected = 1;
  fdt[fd].sock_peer_ip = dst_ip;
  fdt[fd].sock_peer_port = dst_port;
  fdt[fd].sock_error = 0;
  if (lp > 0)
    update_port_path(&fdt[fd], 3, (uint16_t)lp);
  spin_unlock_irqrestore(fd_lock_of(tgid), fl);
  if (nonblock)
    return -EINPROGRESS;
  int wait_ret = tcp_wait_connect(pcb_idx);
  if (wait_ret < 0) {
    tcp_close(pcb_idx);
    spin_lock_irqsave(fd_lock_of(tgid), &fl);
    if (fdt[fd].used && fdt[fd].tcp_pcb == pcb_idx) {
      fdt[fd].tcp_pcb = -1;
      fdt[fd].sock_connected = 0;
      fdt[fd].sock_error = -wait_ret;
    }
    spin_unlock_irqrestore(fd_lock_of(tgid), fl);
    return wait_ret;
  }
  return 0;
}

int64_t sys_getsockname(int fd, void *addr, int *addrlen) {
  struct sock_snap s;
  int rc = fd_snap(fd, &s);
  if (rc < 0)
    return rc;
  if (!addr || !addrlen)
    return -EFAULT;
  int port = s.port;
  if (s.kind == 3 && s.pcb >= 0) {
    int lp = tcp_local_port(s.pcb);
    if (lp >= 0)
      port = lp;
  }
  struct sockaddr_in sa;
  fill_sockaddr(&sa, my_ip, (uint16_t)port);
  int cap = *addrlen;
  if (cap < 0)
    return -EINVAL;
  int n = cap < (int)sizeof(sa) ? cap : (int)sizeof(sa);
  if (n > 0)
    memcpy(addr, &sa, n);
  *addrlen = (int)sizeof(sa);
  return 0;
}

int64_t sys_getpeername(int fd, void *addr, int *addrlen) {
  struct sock_snap s;
  int rc = fd_snap(fd, &s);
  if (rc < 0)
    return rc;
  if (!addr || !addrlen)
    return -EFAULT;
  if (!s.connected)
    return -ENOTCONN;
  if (s.kind == 3 && s.pcb >= 0) {
    uint32_t ip = s.peer_ip;
    uint16_t port = s.peer_port;
    if (tcp_peer(s.pcb, &ip, &port) == 0) {
      s.peer_ip = ip;
      s.peer_port = port;
    }
  }
  struct sockaddr_in sa;
  fill_sockaddr(&sa, s.peer_ip, s.peer_port);
  int cap = *addrlen;
  if (cap < 0)
    return -EINVAL;
  int n = cap < (int)sizeof(sa) ? cap : (int)sizeof(sa);
  if (n > 0)
    memcpy(addr, &sa, n);
  *addrlen = (int)sizeof(sa);
  return 0;
}

int64_t sys_getsockopt(int fd, int level, int optname, void *optval,
                       int *optlen) {
  if (fd < 0 || fd >= MAXFD)
    return -EBADF;
  if (!optlen)
    return -EFAULT;
  int cap = *optlen;
  if (cap < 0)
    return -EINVAL;
  if (!optval && cap > 0)
    return -EFAULT;

  int tgid = current ? current->tgid : 0;
  struct fdent *fdt = fdtable_of();
  uint64_t flags;
  spin_lock_irqsave(fd_lock_of(tgid), &flags);
  if (!fdt[fd].used) {
    spin_unlock_irqrestore(fd_lock_of(tgid), flags);
    return -EBADF;
  }
  struct fdent *e = &fdt[fd];
  int kind = path_kind(e->path);
  if (!kind) {
    spin_unlock_irqrestore(fd_lock_of(tgid), flags);
    return -ENOTSOCK;
  }
  int ival = 0;
  struct timeval tv;
  memset(&tv, 0, sizeof(tv));
  int vlen = (int)sizeof(int);
  void *src = &ival;
  int64_t ret = 0;
  if (level == SOL_SOCKET) {
    switch (optname) {
    case SO_RCVTIMEO:
    case SO_RCVTIMEO_NEW: {
      uint64_t ns = e->sock_rcvtimeo_ns;
      tv.tv_sec = (int64_t)(ns / 1000000000ULL);
      tv.tv_usec = (int64_t)((ns % 1000000000ULL) / 1000ULL);
      src = &tv;
      vlen = (int)sizeof(tv);
      break;
    }
    case SO_SNDTIMEO:
    case SO_SNDTIMEO_NEW: {
      uint64_t ns = e->sock_sndtimeo_ns;
      tv.tv_sec = (int64_t)(ns / 1000000000ULL);
      tv.tv_usec = (int64_t)((ns % 1000000000ULL) / 1000ULL);
      src = &tv;
      vlen = (int)sizeof(tv);
      break;
    }
    case SO_ERROR: {
      int terr = 0;
      if (kind == 3 && e->tcp_pcb >= 0)
        terr = tcp_take_error(e->tcp_pcb);
      ival = e->sock_error;
      e->sock_error = 0;
      if (!ival)
        ival = terr;
      break;
    }
    case SO_TYPE:
      ival = kind == 3 ? SOCK_STREAM : SOCK_DGRAM;
      break;
    case SO_DOMAIN:
      ival = 2;
      break;
    case SO_PROTOCOL:
      ival = kind == 3 ? IPPROTO_TCP
             : kind == 2 ? IPPROTO_ICMP
                         : IPPROTO_UDP;
      break;
    case SO_REUSEADDR:
      ival = e->sock_reuseaddr;
      break;
    case SO_BROADCAST:
      ival = e->sock_broadcast;
      break;
    case SO_KEEPALIVE:
      ival = e->sock_keepalive;
      break;
    case SO_RCVBUF:
      ival = e->sock_rcvbuf;
      break;
    case SO_SNDBUF:
      ival = e->sock_sndbuf;
      break;
    case SO_ACCEPTCONN:
      ival = e->sock_listening;
      break;
    case SO_TIMESTAMP:
    case SO_TIMESTAMP_NEW:
      ival = e->sock_timestamp;
      break;
    default:
      ret = -ENOPROTOOPT;
      break;
    }
  } else if (level == IPPROTO_IP) {
    switch (optname) {
    case IP_RETOPTS:
      vlen = 0;
      break;
    case IP_RECVTTL:
      ival = e->sock_recvttl;
      break;
    case IP_TTL:
      ival = e->sock_ip_ttl;
      break;
    case IP_TOS:
      ival = e->sock_ip_tos;
      break;
    default:
      ret = -ENOPROTOOPT;
      break;
    }
  } else if (level == IPPROTO_TCP) {
    switch (optname) {
    case TCP_NODELAY:
      ival = e->sock_tcp_nodelay;
      break;
    case TCP_FASTOPEN_CONNECT:
      ival = e->sock_tcp_fastopen != 0;
      break;
    case TCP_FASTOPEN:
      ival = e->sock_tcp_fastopen;
      break;
    default:
      ret = -ENOPROTOOPT;
      break;
    }
  } else {
    ret = -ENOPROTOOPT;
  }
  spin_unlock_irqrestore(fd_lock_of(tgid), flags);
  if (ret < 0)
    return ret;
  int n = cap < vlen ? cap : vlen;
  if (n > 0)
    memcpy(optval, src, n);
  *optlen = vlen;
  return 0;
}

struct mmsghdr {
  struct msghdr msg_hdr;
  unsigned int msg_len;
};

int64_t sys_sendmsg(int fd, const void *m, int flags) {
  const struct msghdr *msg = m;
  if (!msg)
    return -EFAULT;
  struct sock_snap s;
  int rc = fd_snap(fd, &s);
  if (rc < 0)
    return rc;
  if (msg->msg_iovlen > 1024)
    return -EMSGSIZE;
  size_t limit = s.kind == 3 ? 65536 : 1458;
  size_t total = 0;
  for (size_t i = 0; i < msg->msg_iovlen; i++) {
    size_t n = msg->msg_iov[i].iov_len;
    if (n > limit - total)
      return -EMSGSIZE;
    total += n;
  }
  uint8_t *buf = kmalloc(total ? total : 1);
  if (!buf)
    return -ENOMEM;
  size_t off = 0;
  for (size_t i = 0; i < msg->msg_iovlen; i++) {
    size_t n = msg->msg_iov[i].iov_len;
    if (n) {
      memcpy(buf + off, msg->msg_iov[i].iov_base, n);
      off += n;
    }
  }
  const void *dest = msg->msg_name;
  int destlen = msg->msg_namelen;
  int64_t ret;
  if (s.kind == 3)
    ret = tcp_send_fd(fd, buf, total, flags);
  else
    ret = sys_sendto(fd, buf, total, flags, dest, destlen);
  kfree(buf);
  return ret;
}

int64_t sys_sendmmsg(int fd, void *msgvec, unsigned int vlen, int flags) {
  struct mmsghdr *vec = msgvec;
  if (vlen > 1024)
    return -EINVAL;
  if (vlen && !vec)
    return -EFAULT;
  unsigned int done = 0;
  for (; done < vlen; done++) {
    int64_t ret = sys_sendmsg(fd, &vec[done].msg_hdr, flags);
    if (ret < 0)
      return done ? (int64_t)done : ret;
    vec[done].msg_len = (unsigned int)ret;
    if (flags & MSG_WAITFORONE)
      flags |= MSG_DONTWAIT;
  }
  return (int64_t)done;
}

static int64_t recvmsg_impl(int fd, void *m, int flags, int has_deadline,
                            uint64_t deadline_override) {
  struct msghdr *msg = m;
  if (!msg)
    return -EFAULT;
  struct sock_snap s;
  int rc = fd_snap(fd, &s);
  if (rc < 0)
    return rc;
  if (msg->msg_iovlen > 1024)
    return -EMSGSIZE;
  if (s.kind == 3) {
    if (s.shut_rd) {
      msg->msg_controllen = 0;
      msg->msg_flags = 0;
      return 0;
    }
    if (s.pcb < 0)
      return -ENOTCONN;
    if (flags & MSG_ERRQUEUE)
      return -EAGAIN;
    size_t total = 0;
    for (size_t i = 0; i < msg->msg_iovlen; i++) {
      size_t n = msg->msg_iov[i].iov_len;
      if (n > 16384 - total) {
        total = 16384;
        break;
      }
      total += n;
    }
    if (total == 0) {
      msg->msg_controllen = 0;
      msg->msg_flags = 0;
      return 0;
    }
    uint8_t *buf = kmalloc(total);
    if (!buf)
      return -ENOMEM;
    int64_t ret = tcp_recv_snap(&s, buf, total, flags, has_deadline,
                                deadline_override);
    if (ret > 0)
      ret = copy_to_iov(msg->msg_iov, msg->msg_iovlen, buf, (int)ret);
    if (ret >= 0)
      fill_msghdr_name(msg, s.peer_ip, s.peer_port);
    msg->msg_controllen = 0;
    msg->msg_flags = 0;
    kfree(buf);
    return ret;
  }
  if (flags & MSG_ERRQUEUE)
    return -EAGAIN;
  size_t total = 0;
  for (size_t i = 0; i < msg->msg_iovlen; i++)
    total += msg->msg_iov[i].iov_len;
  size_t cap = total > 1500 ? 1500 : total;
  uint8_t *buf = kmalloc(cap ? cap : 1);
  if (!buf)
    return -ENOMEM;
  struct recv_result res;
  memset(&res, 0, sizeof(res));
  int64_t ret = sock_recv_dgram(&s, buf, cap, flags, &res, has_deadline,
                                deadline_override);
  if (ret > 0)
    ret = copy_to_iov(msg->msg_iov, msg->msg_iovlen, buf, (int)ret);
  if (ret >= 0) {
    fill_msghdr_name(msg, res.src_ip, res.src_port);
    size_t ctlcap = msg->msg_controllen;
    msg->msg_controllen = 0;
    if (msg->msg_control) {
      size_t off = 0;
      if (s.timestamp && ctlcap >= off + 32) {
        uint8_t cbuf[32];
        memset(cbuf, 0, sizeof(cbuf));
        *(uint64_t *)cbuf = 32;
        *(int *)(cbuf + 8) = SOL_SOCKET;
        *(int *)(cbuf + 12) = SCM_TIMESTAMP;
        uint64_t ns = res.timestamp_ns ? res.timestamp_ns
                                       : clock_realtime_ns();
        struct timeval tv;
        tv.tv_sec = (int64_t)(ns / 1000000000ULL);
        tv.tv_usec = (int64_t)((ns % 1000000000ULL) / 1000ULL);
        memcpy(cbuf + 16, &tv, sizeof(tv));
        memcpy((uint8_t *)msg->msg_control + off, cbuf, sizeof(cbuf));
        off += 32;
      }
      if (s.kind == 2 && s.recvttl && ctlcap >= off + 24) {
        uint8_t cbuf[24];
        memset(cbuf, 0, sizeof(cbuf));
        *(uint64_t *)cbuf = 20;
        *(int *)(cbuf + 8) = 0;
        *(int *)(cbuf + 12) = 2;
        *(int *)(cbuf + 16) = res.ttl;
        memcpy((uint8_t *)msg->msg_control + off, cbuf, sizeof(cbuf));
        off += 24;
      }
      msg->msg_controllen = off;
    }
    msg->msg_flags = 0;
  }
  kfree(buf);
  return ret;
}

int64_t sys_recvmsg(int fd, void *m, int flags) {
  return recvmsg_impl(fd, m, flags, 0, 0);
}

int64_t sys_recvmmsg(int fd, void *msgvec, unsigned int vlen, int flags,
                     const void *timeout) {
  struct mmsghdr *vec = msgvec;
  if (vlen > 1024)
    return -EINVAL;
  if (vlen && !vec)
    return -EFAULT;
  int has_deadline = 0;
  uint64_t deadline = 0;
  if (timeout) {
    struct timespec ts;
    memcpy(&ts, timeout, sizeof(ts));
    if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000LL)
      return -EINVAL;
    uint64_t ns = (uint64_t)ts.tv_sec * 1000000000ULL +
                  (uint64_t)ts.tv_nsec;
    has_deadline = 1;
    deadline = clock_monotonic_ns() + ns;
  }
  unsigned int done = 0;
  for (; done < vlen; done++) {
    int64_t ret = recvmsg_impl(fd, &vec[done].msg_hdr, flags, has_deadline,
                               deadline);
    if (ret < 0) {
      if (done &&
          (ret == -EAGAIN || ret == -EINTR || ret == -ETIMEDOUT))
        break;
      return done ? (int64_t)done : ret;
    }
    vec[done].msg_len = (unsigned int)ret;
    if (flags & MSG_WAITFORONE)
      flags |= MSG_DONTWAIT;
  }
  return (int64_t)done;
}

int64_t sys_shutdown(int fd, int how) {
  if (how != 0 && how != 1 && how != 2)
    return -EINVAL;
  if (fd < 0 || fd >= MAXFD)
    return -EBADF;
  int tgid = current ? current->tgid : 0;
  struct fdent *fdt = fdtable_of();
  uint64_t fl;
  spin_lock_irqsave(fd_lock_of(tgid), &fl);
  if (!fdt[fd].used) {
    spin_unlock_irqrestore(fd_lock_of(tgid), fl);
    return -EBADF;
  }
  struct fdent *e = &fdt[fd];
  int kind = path_kind(e->path);
  if (!kind) {
    spin_unlock_irqrestore(fd_lock_of(tgid), fl);
    return -ENOTSOCK;
  }
  if (kind == 3) {
    int pcb = e->tcp_pcb;
    spin_unlock_irqrestore(fd_lock_of(tgid), fl);
    if (pcb < 0)
      return -ENOTCONN;
    int r = tcp_shutdown(pcb, how);
    if (r < 0)
      return r;
    spin_lock_irqsave(fd_lock_of(tgid), &fl);
    if (fdt[fd].used) {
      if (how == 0 || how == 2)
        fdt[fd].sock_shut_rd = 1;
      if (how == 1 || how == 2)
        fdt[fd].sock_shut_wr = 1;
    }
    spin_unlock_irqrestore(fd_lock_of(tgid), fl);
    return 0;
  }
  if (!e->sock_connected) {
    spin_unlock_irqrestore(fd_lock_of(tgid), fl);
    return -ENOTCONN;
  }
  if (how == 0 || how == 2)
    e->sock_shut_rd = 1;
  if (how == 1 || how == 2)
    e->sock_shut_wr = 1;
  spin_unlock_irqrestore(fd_lock_of(tgid), fl);
  return 0;
}
#endif
