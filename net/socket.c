#include <autoconf.h>
#include <kernel/console.h>
#include <kernel/fs.h>
#include <kernel/kmalloc.h>
#include <kernel/proc.h>
#include <kernel/string.h>
#include <kernel/syscall.h>
#include <kernel/types.h>
#include <kernel/fd.h>

#ifdef CONFIG_NET

extern int net_send_udp(uint32_t dst_ip, uint16_t src_port, uint16_t dst_port,
                        uint8_t *data, int len);
extern int net_send_icmp(uint32_t dst_ip, uint8_t *data, int len);
extern uint32_t my_ip;
extern void yield(void);
extern void put_u64(uint64_t v);

struct udp_packet {
  uint32_t src_ip;
  uint16_t src_port;
  uint16_t dst_port;
  int len;
  uint8_t data[1500];
  struct udp_packet *next;
  int in_use;
};
extern struct udp_packet *net_recv_udp(uint16_t port);
extern int net_udp_pending(uint16_t port);
extern void net_free_udp(struct udp_packet *p);

struct icmp_packet {
  uint32_t src_ip;
  uint16_t id;
  uint8_t ttl;
  int len;
  uint8_t data[1500];
  struct icmp_packet *next;
  int in_use;
};
extern struct icmp_packet *net_recv_icmp(uint16_t id);
extern int net_icmp_pending(uint16_t id);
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

#define MSG_DONTWAIT 0x40
#define MSG_ERRQUEUE 0x2000

extern struct fdent *fdtable_of(void);

extern int tcp_listen(uint16_t port);
extern int tcp_accept(int pcb_idx);
extern int tcp_read(int pcb_idx, void *buf, int len);
extern int tcp_write(int pcb_idx, void *buf, int len);

static int tcp_pcbs[64];
static int ip_recvttl[64];
static uint32_t icmp_next_id;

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
  if (msg->msg_name && msg->msg_namelen > 0) {
    struct sockaddr_in sa;
    fill_sockaddr(&sa, ip, port);
    int n = msg->msg_namelen < (int)sizeof(sa) ? msg->msg_namelen
                                              : (int)sizeof(sa);
    memcpy(msg->msg_name, &sa, n);
  }
  msg->msg_namelen = (int)sizeof(struct sockaddr_in);
}

int tcp_get_pcb(int fd) {
  if (fd >= 0 && fd < 64)
    return tcp_pcbs[fd];
  return -1;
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

int64_t sys_setsockopt(int fd, int level, int optname, const void *optval,
                       int optlen) {
  if (fd >= 0 && fd < 64 && level == 0 && optname == 12 &&
      optval && optlen >= (int)sizeof(int)) {
    int v;
    memcpy(&v, optval, sizeof(int));
    ip_recvttl[fd] = v != 0;
  }
  return 0;
}

int64_t sys_socket(int domain, int type, int protocol) {
  if (domain != 2)
    return -EAFNOSUPPORT;
  if (type != 2 && type != 1)
    return -ESOCKTNOSUPPORT;

  int tgid = current ? current->tgid : 0;
  struct fdent *fdt = fdtable_of();
  uint64_t flags;
  spin_lock_irqsave(fd_lock_of(tgid), &flags);
  for (int i = 3; i < 64; i++) {
    if (!fdt[i].used) {
      fdt[i].used = 1;
      if (type == 2 && protocol == 1) {
        char idstr[10];
        port_to_str(idstr, icmp_new_id());
        strcpy(fdt[i].path, "/net/icmp/");
        strcat(fdt[i].path, idstr);
      } else {
        strcpy(fdt[i].path, type == 2 ? "/net/udp/0" : "/net/tcp/0");
      }
      fdt[i].flags = 0;
      tcp_pcbs[i] = -1;
      ip_recvttl[i] = 0;
      spin_unlock_irqrestore(fd_lock_of(tgid), flags);
      return i;
    }
  }
  spin_unlock_irqrestore(fd_lock_of(tgid), flags);
  return -EMFILE;
}

int64_t sys_bind(int fd, const struct sockaddr_in *addr, int addrlen) {
  (void)addrlen;
  if (fd < 0 || fd >= 64)
    return -EBADF;
  int tgid = current ? current->tgid : 0;
  uint16_t port = (addr->sin_port >> 8) | (addr->sin_port << 8);
  char port_str[10];
  port_to_str(port_str, port);

  struct fdent *fdt = fdtable_of();
  uint64_t flags;
  spin_lock_irqsave(fd_lock_of(tgid), &flags);
  if (!fdt[fd].used) {
    spin_unlock_irqrestore(fd_lock_of(tgid), flags);
    return -EBADF;
  }
  if (strncmp(fdt[fd].path, "/net/udp/", 9) != 0 &&
      strncmp(fdt[fd].path, "/net/tcp/", 9) != 0 &&
      strncmp(fdt[fd].path, "/net/icmp/", 10) != 0) {
    spin_unlock_irqrestore(fd_lock_of(tgid), flags);
    return -ENOTSOCK;
  }
  if (strncmp(fdt[fd].path, "/net/icmp/", 10) == 0) {
    if (port != 0) {
      strcpy(fdt[fd].path, "/net/icmp/");
      strcat(fdt[fd].path, port_str);
    }
  } else {
    strcpy(fdt[fd].path, strncmp(fdt[fd].path, "/net/udp/", 9) == 0
                             ? "/net/udp/"
                             : "/net/tcp/");
    strcat(fdt[fd].path, port_str);
  }
  spin_unlock_irqrestore(fd_lock_of(tgid), flags);
  return 0;
}

int64_t sys_sendto(int fd, const void *buf, size_t len, int flags,
                   const struct sockaddr_in *dest_addr, int addrlen) {
  (void)flags;
  (void)addrlen;
  if (fd < 0 || fd >= 64)
    return -EBADF;
  int tgid = current ? current->tgid : 0;
  struct fdent *fdt = fdtable_of();
  uint64_t fl;
  spin_lock_irqsave(fd_lock_of(tgid), &fl);
  if (!fdt[fd].used) {
    spin_unlock_irqrestore(fd_lock_of(tgid), fl);
    return -EBADF;
  }
  int kind = 0;
  int src_port = 0;
  if (strncmp(fdt[fd].path, "/net/udp/", 9) == 0) {
    kind = 1;
    src_port = str_to_port(fdt[fd].path + 9);
  } else if (strncmp(fdt[fd].path, "/net/icmp/", 10) == 0) {
    kind = 2;
    src_port = str_to_port(fdt[fd].path + 10);
  }
  spin_unlock_irqrestore(fd_lock_of(tgid), fl);
  if (!kind)
    return -ENOTSOCK;
  if (!dest_addr)
    return -EINVAL;
  uint32_t dst_ip = dest_addr->sin_addr;

  if (kind == 1) {
    uint16_t dst_port = (dest_addr->sin_port >> 8) |
                        (dest_addr->sin_port << 8);
    return net_send_udp(dst_ip, src_port, dst_port, (uint8_t *)buf, len);
  }

  if (len < 8 || len > 1466)
    return -EINVAL;
  uint8_t tmp[1500];
  memcpy(tmp, buf, len);
  if (tmp[0] == 8 && tmp[1] == 0) {
    tmp[4] = (src_port >> 8) & 0xFF;
    tmp[5] = src_port & 0xFF;
  }
  int ret = net_send_icmp(dst_ip, tmp, (int)len);
  return ret < 0 ? -EINVAL : ret;
}

int64_t sys_recvfrom(int fd, void *buf, size_t len, int flags,
                     struct sockaddr_in *src_addr, int *addrlen) {
  if (fd < 0 || fd >= 64)
    return -EBADF;
  int tgid = current ? current->tgid : 0;
  struct fdent *fdt = fdtable_of();
  uint64_t fl;
  spin_lock_irqsave(fd_lock_of(tgid), &fl);
  if (!fdt[fd].used) {
    spin_unlock_irqrestore(fd_lock_of(tgid), fl);
    return -EBADF;
  }
  int kind = 0;
  int port = 0;
  int nonblock = (fdt[fd].flags & O_NONBLOCK) != 0 ||
                 (flags & MSG_DONTWAIT) != 0;
  if (strncmp(fdt[fd].path, "/net/udp/", 9) == 0) {
    kind = 1;
    port = str_to_port(fdt[fd].path + 9);
  } else if (strncmp(fdt[fd].path, "/net/icmp/", 10) == 0) {
    kind = 2;
    port = str_to_port(fdt[fd].path + 10);
  }
  spin_unlock_irqrestore(fd_lock_of(tgid), fl);
  if (!kind)
    return -ENOTSOCK;
  while (1) {
    if (kind == 1) {
      struct udp_packet *pkt = net_recv_udp(port);
      if (pkt) {
        size_t copy_len = pkt->len < (int)len ? pkt->len : (int)len;
        memcpy(buf, pkt->data, copy_len);
        fill_sockaddr(src_addr, pkt->src_ip, pkt->src_port);
        if (addrlen)
          *addrlen = (int)sizeof(struct sockaddr_in);
        net_free_udp(pkt);
        return copy_len;
      }
    } else {
      struct icmp_packet *pkt = net_recv_icmp(port);
      if (pkt) {
        size_t copy_len = pkt->len < (int)len ? pkt->len : (int)len;
        memcpy(buf, pkt->data, copy_len);
        fill_sockaddr(src_addr, pkt->src_ip, 0);
        if (addrlen)
          *addrlen = (int)sizeof(struct sockaddr_in);
        net_free_icmp(pkt);
        return copy_len;
      }
    }
    if (nonblock)
      return -EAGAIN;
    if (signal_interrupt())
      return -EINTR;
    yield();
  }
}

int64_t sys_listen(int fd, int backlog) {
  (void)backlog;
  if (fd < 0 || fd >= 64)
    return -EBADF;
  int tgid = current ? current->tgid : 0;
  struct fdent *fdt = fdtable_of();
  uint64_t fl;
  spin_lock_irqsave(fd_lock_of(tgid), &fl);
  if (!fdt[fd].used) {
    spin_unlock_irqrestore(fd_lock_of(tgid), fl);
    return -EBADF;
  }
  if (strncmp(fdt[fd].path, "/net/tcp/", 9) != 0) {
    spin_unlock_irqrestore(fd_lock_of(tgid), fl);
    return -ENOTSOCK;
  }
  int port = str_to_port(fdt[fd].path + 9);
  spin_unlock_irqrestore(fd_lock_of(tgid), fl);
  tcp_pcbs[fd] = tcp_listen(port);
  return tcp_pcbs[fd] >= 0 ? 0 : -1;
}

int64_t sys_accept(int fd, void *addr, int *addrlen) {
  (void)addr;
  (void)addrlen;
  if (fd < 0 || fd >= 64)
    return -EBADF;
  int tgid = current ? current->tgid : 0;
  struct fdent *fdt = fdtable_of();
  uint64_t fl;
  spin_lock_irqsave(fd_lock_of(tgid), &fl);
  if (!fdt[fd].used) {
    spin_unlock_irqrestore(fd_lock_of(tgid), fl);
    return -EBADF;
  }
  int listen_pcb = tcp_pcbs[fd];
  spin_unlock_irqrestore(fd_lock_of(tgid), fl);
  if (listen_pcb < 0)
    return -EINVAL;

  int pcb_idx = tcp_accept(listen_pcb);
  if (pcb_idx < 0)
    return -EINTR;

  spin_lock_irqsave(fd_lock_of(tgid), &fl);
  for (int i = 3; i < 64; i++) {
    if (!fdt[i].used) {
      fdt[i].used = 1;
      strcpy(fdt[i].path, "/net/tcp/est");
      tcp_pcbs[i] = pcb_idx;
      spin_unlock_irqrestore(fd_lock_of(tgid), fl);
      return i;
    }
  }
  spin_unlock_irqrestore(fd_lock_of(tgid), fl);
  return -EMFILE;
}

int64_t sys_tcp_read(int fd, void *buf, size_t len) {
  if (fd < 0 || fd >= 64)
    return -EBADF;
  int tgid = current ? current->tgid : 0;
  struct fdent *fdt = fdtable_of();
  uint64_t fl;
  spin_lock_irqsave(fd_lock_of(tgid), &fl);
  if (!fdt[fd].used) {
    spin_unlock_irqrestore(fd_lock_of(tgid), fl);
    return -EBADF;
  }
  int pcb = tcp_pcbs[fd];
  spin_unlock_irqrestore(fd_lock_of(tgid), fl);
  if (pcb < 0)
    return -EINVAL;
  return tcp_read(pcb, buf, len);
}

int64_t sys_tcp_write(int fd, const void *buf, size_t len) {
  if (fd < 0 || fd >= 64)
    return -EBADF;
  if (len > 0x7FFFFFFFUL)
    return -EINVAL;
  int tgid = current ? current->tgid : 0;
  struct fdent *fdt = fdtable_of();
  uint64_t fl;
  spin_lock_irqsave(fd_lock_of(tgid), &fl);
  if (!fdt[fd].used) {
    spin_unlock_irqrestore(fd_lock_of(tgid), fl);
    return -EBADF;
  }
  int pcb = tcp_pcbs[fd];
  spin_unlock_irqrestore(fd_lock_of(tgid), fl);
  if (pcb < 0)
    return -EINVAL;
  return tcp_write(pcb, (void *)buf, len);
}

int64_t sys_connect(int fd, const void *addr, int addrlen) {
  (void)addrlen;
  if (fd < 0 || fd >= 64)
    return -EBADF;
  int tgid = current ? current->tgid : 0;
  struct fdent *fdt = fdtable_of();
  uint64_t fl;
  spin_lock_irqsave(fd_lock_of(tgid), &fl);
  if (!fdt[fd].used) {
    spin_unlock_irqrestore(fd_lock_of(tgid), fl);
    return -EBADF;
  }
  if (strncmp(fdt[fd].path, "/net/udp/", 9) == 0 ||
      strncmp(fdt[fd].path, "/net/icmp/", 10) == 0) {
    spin_unlock_irqrestore(fd_lock_of(tgid), fl);
    return 0;
  }
  if (strncmp(fdt[fd].path, "/net/tcp/", 9) != 0) {
    spin_unlock_irqrestore(fd_lock_of(tgid), fl);
    return -ENOTSOCK;
  }
  spin_unlock_irqrestore(fd_lock_of(tgid), fl);
  const struct sockaddr_in *sin = addr;
  uint32_t dst_ip = sin->sin_addr;
  uint16_t dst_port = (sin->sin_port >> 8) | (sin->sin_port << 8);
  extern int tcp_connect(uint32_t dst_ip, uint16_t dst_port);
  extern int tcp_wait_connect(int pcb_idx);
  int pcb_idx = tcp_connect(dst_ip, dst_port);
  if (pcb_idx < 0)
    return -ECONNREFUSED;
  spin_lock_irqsave(fd_lock_of(tgid), &fl);
  if (fdt[fd].used)
    tcp_pcbs[fd] = pcb_idx;
  spin_unlock_irqrestore(fd_lock_of(tgid), fl);
  int wait_ret = tcp_wait_connect(pcb_idx);
  return wait_ret;
}

int64_t sys_getsockname(int fd, void *addr, int *addrlen) {
  if (fd < 0 || fd >= 64)
    return -EBADF;
  int tgid = current ? current->tgid : 0;
  struct fdent *fdt = fdtable_of();
  uint64_t fl;
  spin_lock_irqsave(fd_lock_of(tgid), &fl);
  if (!fdt[fd].used) {
    spin_unlock_irqrestore(fd_lock_of(tgid), fl);
    return -EBADF;
  }
  int port = -1;
  if (strncmp(fdt[fd].path, "/net/udp/", 9) == 0)
    port = str_to_port(fdt[fd].path + 9);
  else if (strncmp(fdt[fd].path, "/net/icmp/", 10) == 0)
    port = str_to_port(fdt[fd].path + 10);
  else if (strncmp(fdt[fd].path, "/net/tcp/", 9) == 0)
    port = str_to_port(fdt[fd].path + 9);
  spin_unlock_irqrestore(fd_lock_of(tgid), fl);
  if (port < 0)
    return -ENOTSOCK;
  if (!addr || !addrlen)
    return -EFAULT;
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

int64_t sys_getsockopt(int fd, int level, int optname, void *optval,
                       int *optlen) {
  (void)level;
  (void)optname;
  if (fd < 0 || fd >= 64)
    return -EBADF;
  int tgid = current ? current->tgid : 0;
  struct fdent *fdt = fdtable_of();
  uint64_t fl;
  spin_lock_irqsave(fd_lock_of(tgid), &fl);
  if (!fdt[fd].used) {
    spin_unlock_irqrestore(fd_lock_of(tgid), fl);
    return -EBADF;
  }
  int is_sock = strncmp(fdt[fd].path, "/net/", 5) == 0;
  spin_unlock_irqrestore(fd_lock_of(tgid), fl);
  if (!is_sock)
    return -ENOTSOCK;
  if (!optlen)
    return -EFAULT;
  if (optval && *optlen > 0) {
    int val = 0x7FFFFFFF;
    int n = *optlen < (int)sizeof(int) ? *optlen : (int)sizeof(int);
    memcpy(optval, &val, n);
  }
  *optlen = (int)sizeof(int);
  return 0;
}

int64_t sys_sendmsg(int fd, const void *m, int flags) {
  const struct msghdr *msg = m;
  if (!msg)
    return -EFAULT;
  uint8_t tmp[1500];
  int total = 0;
  for (size_t i = 0; i < msg->msg_iovlen; i++) {
    size_t n = msg->msg_iov[i].iov_len;
    if ((size_t)total + n > sizeof(tmp))
      return -EINVAL;
    if (n)
      memcpy(tmp + total, msg->msg_iov[i].iov_base, n);
    total += (int)n;
  }
  if (!msg->msg_name || msg->msg_namelen < (int)sizeof(struct sockaddr_in))
    return -EINVAL;
  return sys_sendto(fd, tmp, (size_t)total, flags,
                    (const struct sockaddr_in *)msg->msg_name,
                    msg->msg_namelen);
}

int64_t sys_recvmsg(int fd, void *m, int flags) {
  struct msghdr *msg = m;
  if (!msg)
    return -EFAULT;
  if (fd < 0 || fd >= 64)
    return -EBADF;
  int tgid = current ? current->tgid : 0;
  struct fdent *fdt = fdtable_of();
  uint64_t fl;
  spin_lock_irqsave(fd_lock_of(tgid), &fl);
  if (!fdt[fd].used) {
    spin_unlock_irqrestore(fd_lock_of(tgid), fl);
    return -EBADF;
  }
  int kind = 0;
  int port = 0;
  int nonblock = (fdt[fd].flags & O_NONBLOCK) != 0 ||
                 (flags & MSG_DONTWAIT) != 0;
  if (strncmp(fdt[fd].path, "/net/udp/", 9) == 0) {
    kind = 1;
    port = str_to_port(fdt[fd].path + 9);
  } else if (strncmp(fdt[fd].path, "/net/icmp/", 10) == 0) {
    kind = 2;
    port = str_to_port(fdt[fd].path + 10);
  }
  spin_unlock_irqrestore(fd_lock_of(tgid), fl);
  if (!kind)
    return -ENOTSOCK;
  if (flags & MSG_ERRQUEUE)
    return -EAGAIN;
  while (1) {
    if (kind == 1) {
      struct udp_packet *pkt = net_recv_udp(port);
      if (pkt) {
        int ret = copy_to_iov(msg->msg_iov, msg->msg_iovlen, pkt->data,
                              pkt->len);
        fill_msghdr_name(msg, pkt->src_ip, pkt->src_port);
        msg->msg_controllen = 0;
        msg->msg_flags = 0;
        net_free_udp(pkt);
        return ret;
      }
    } else {
      struct icmp_packet *pkt = net_recv_icmp(port);
      if (pkt) {
        int ret = copy_to_iov(msg->msg_iov, msg->msg_iovlen, pkt->data,
                              pkt->len);
        fill_msghdr_name(msg, pkt->src_ip, 0);
        size_t ctlcap = msg->msg_controllen;
        msg->msg_controllen = 0;
        if (ip_recvttl[fd] && msg->msg_control && ctlcap >= 24) {
          uint8_t cbuf[24];
          memset(cbuf, 0, sizeof(cbuf));
          *(uint64_t *)cbuf = 20;
          *(int *)(cbuf + 8) = 0;
          *(int *)(cbuf + 12) = 2;
          *(int *)(cbuf + 16) = pkt->ttl;
          memcpy(msg->msg_control, cbuf, sizeof(cbuf));
          msg->msg_controllen = sizeof(cbuf);
        }
        msg->msg_flags = 0;
        net_free_icmp(pkt);
        return ret;
      }
    }
    if (nonblock)
      return -EAGAIN;
    if (signal_interrupt())
      return -EINTR;
    yield();
  }
}
#endif
