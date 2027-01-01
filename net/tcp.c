#include <autoconf.h>
#include <kernel/console.h>
#include <kernel/kmalloc.h>
#include <kernel/string.h>
#include <kernel/types.h>
#include <kernel/arch.h>
#include <kernel/spinlock.h>
#include <kernel/syscall.h>
#include <kernel/time.h>

#ifdef CONFIG_NET
extern void netif_tx(uint8_t *pkt, int len);
extern uint32_t my_ip;
extern void net_poll_rx(void);
extern void yield(void);
extern void put_u64(uint64_t v);
extern void con_puts(const char *s);

struct tcp_pcb {
  uint32_t local_ip, remote_ip;
  uint16_t local_port, remote_port;
  uint32_t seq, ack;
  uint8_t state;
  uint8_t rx_buf[16384];
  int rx_len;
  int used;
  int listen_pcb;
  int err;
};
#define MAX_TCP 8
#define TCP_MSS 1460
static struct tcp_pcb tcps[MAX_TCP];
static spinlock_t tcp_lock = SPINLOCK_INIT;
static uint16_t ephemeral_port = 49152;

static uint32_t swap32(uint32_t v) {
  return ((v >> 24) & 0xFF) | ((v >> 8) & 0xFF00) | ((v << 8) & 0xFF0000) |
         ((v << 24) & 0xFF000000);
}

static uint16_t tcp_checksum(uint32_t src, uint32_t dst, uint8_t *tcp, int len) {
  uint32_t sum = 0;
  uint32_t src_net = swap32(src);
  uint32_t dst_net = swap32(dst);
  sum += (src_net >> 16) & 0xFFFF;
  sum += src_net & 0xFFFF;
  sum += (dst_net >> 16) & 0xFFFF;
  sum += dst_net & 0xFFFF;
  sum += 6;
  sum += len;

  for (int i = 0; i < len - 1; i += 2) {
    sum += (tcp[i] << 8) | tcp[i + 1];
  }
  if (len & 1) {
    sum += tcp[len - 1] << 8;
  }

  while (sum >> 16)
    sum = (sum & 0xFFFF) + (sum >> 16);
  return ~sum;
}

static int send_tcp(uint32_t dst_ip, uint16_t src_port, uint16_t dst_port,
                    uint32_t seq, uint32_t ack, uint8_t flags, uint8_t *data,
                    int len, uint16_t window, uint8_t *opts, int opts_len,
                    int resolve) {
  if (len < 0 || opts_len < 0 || opts_len > 40 || len > TCP_MSS - opts_len)
    return -1;
  uint8_t pkt[14 + 20 + 20 + TCP_MSS];
  int tcp_hdr_len = 20 + opts_len;
  int tcp_len = tcp_hdr_len + len;
  int total_len = 14 + 20 + tcp_len;

  uint8_t dst_mac[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
  extern int arp_resolve(uint32_t ip, uint8_t *out_mac);
  extern int arp_resolve_nonblock(uint32_t ip, uint8_t *out_mac);
  extern uint32_t my_mask, my_gw;
  uint32_t next_hop = dst_ip;
  if ((dst_ip & my_mask) != (my_ip & my_mask))
    next_hop = my_gw;
  if (next_hop) {
    if (resolve)
      arp_resolve(next_hop, dst_mac);
    else
      arp_resolve_nonblock(next_hop, dst_mac);
  }

  memcpy(pkt, dst_mac, 6);
  extern uint8_t my_mac[6];
  memcpy(pkt + 6, my_mac, 6);
  pkt[12] = 0x08;
  pkt[13] = 0x00;
  pkt[14] = 0x45;
  pkt[15] = 0x00;
  uint16_t ip_len = 20 + tcp_len;
  pkt[16] = ip_len >> 8;
  pkt[17] = ip_len & 0xFF;
  pkt[18] = 0;
  pkt[19] = 1;
  pkt[20] = 0x40;
  pkt[21] = 0x00;
  pkt[22] = 64;
  pkt[23] = 6;

  *(uint32_t *)(pkt + 26) = my_ip;
  *(uint32_t *)(pkt + 30) = dst_ip;

  pkt[24] = 0;
  pkt[25] = 0;
  extern uint16_t ip_checksum(void *data, int len);
  uint16_t csum = ip_checksum(pkt + 14, 20);
  pkt[24] = csum >> 8;
  pkt[25] = csum & 0xFF;

  uint8_t *tcp = pkt + 34;
  tcp[0] = src_port >> 8;
  tcp[1] = src_port & 0xFF;
  tcp[2] = dst_port >> 8;
  tcp[3] = dst_port & 0xFF;
  *(uint32_t *)(tcp + 4) = swap32(seq);
  *(uint32_t *)(tcp + 8) = swap32(ack);
  
  tcp[12] = ((tcp_hdr_len / 4) << 4);
  tcp[13] = flags;
  
  tcp[14] = window >> 8;
  tcp[15] = window & 0xFF;
  
  tcp[16] = 0;
  tcp[17] = 0;
  tcp[18] = 0;
  tcp[19] = 0;
  
  if (opts && opts_len > 0) {
    memcpy(tcp + 20, opts, opts_len);
  }
  
  if (data && len > 0) {
    memcpy(tcp + tcp_hdr_len, data, len);
  }

  uint16_t tcp_csum = tcp_checksum(my_ip, dst_ip, tcp, tcp_len);
  tcp[16] = tcp_csum >> 8;
  tcp[17] = tcp_csum & 0xFF;

  if (total_len < 60) {
    memset(pkt + total_len, 0, 60 - total_len);
    total_len = 60;
  }

  netif_tx(pkt, total_len);
  return 0;
}

static void tcp_prepare_arp(uint32_t dst_ip) {
  extern int arp_resolve(uint32_t ip, uint8_t *out_mac);
  extern uint32_t my_mask, my_gw;
  uint32_t next_hop = dst_ip;
  if ((dst_ip & my_mask) != (my_ip & my_mask))
    next_hop = my_gw;
  if (next_hop) {
    uint8_t mac[6];
    arp_resolve(next_hop, mac);
  }
}

static void tcp_input_inner(uint8_t *tcp, int len, uint32_t src_ip,
                            uint32_t dst_ip __attribute__((unused))) {
  if (len < 20) return;

  uint8_t data_off = (tcp[12] >> 4) * 4;
  if (data_off < 20 || data_off > len) return;

  uint16_t src_port = (tcp[0] << 8) | tcp[1];
  uint16_t dst_port = (tcp[2] << 8) | tcp[3];
  uint32_t seq = swap32(*(uint32_t *)(tcp + 4));
  uint8_t flags = tcp[13];

  uint8_t *payload = tcp + data_off;
  int payload_len = len - data_off;

  struct tcp_pcb *pcb = NULL;

  for (int i = 0; i < MAX_TCP; i++) {
    if (tcps[i].used && tcps[i].local_port == dst_port &&
        tcps[i].remote_ip == src_ip && tcps[i].remote_port == src_port &&
        tcps[i].state != 0 && tcps[i].state != 1) {
      pcb = &tcps[i];
      break;
    }
  }

  if (!pcb) {
    for (int i = 0; i < MAX_TCP; i++) {
      if (tcps[i].used && tcps[i].local_port == dst_port && tcps[i].state == 1) {
        pcb = &tcps[i];
        break;
      }
    }
  }

  if (!pcb) {
      return;
  }

  if ((flags & 0x04) && pcb->state != 1) {
    if (pcb->state == 2 && pcb->listen_pcb >= 0) {
      pcb->used = 0;
      pcb->state = 0;
      pcb->err = 0;
      return;
    }
    pcb->err = pcb->state == 2 ? ECONNREFUSED : ECONNRESET;
    pcb->state = 0;
    return;
  }

  if (pcb->state == 2 && pcb->listen_pcb < 0 &&
      (flags & 0x12) == 0x12) {
    pcb->ack = seq + 1;
    uint16_t win = sizeof(pcb->rx_buf);
    send_tcp(pcb->remote_ip, pcb->local_port, pcb->remote_port, pcb->seq, pcb->ack, 0x10, NULL, 0, win, NULL, 0, 0);
    pcb->state = 3;
    pcb->err = 0;
    return;
  }

  if (pcb->state == 2 && pcb->listen_pcb >= 0 &&
      (flags & 0x10) && !(flags & 0x02)) {
    pcb->state = 3;
    pcb->err = 0;
  }

  if (pcb->state == 1 && (flags & 0x02)) {
    int new_idx = -1;
    for (int i = 0; i < MAX_TCP; i++) {
      if (!tcps[i].used) { new_idx = i; break; }
    }
    if (new_idx == -1) return;

    struct tcp_pcb *new_pcb = &tcps[new_idx];
    new_pcb->used = 1;
    new_pcb->state = 2;
    new_pcb->local_ip = pcb->local_ip;
    new_pcb->local_port = pcb->local_port;
    new_pcb->remote_ip = src_ip;
    new_pcb->remote_port = src_port;
    new_pcb->ack = seq + 1;
    new_pcb->seq = 1000 + new_idx;
    new_pcb->rx_len = 0;
    new_pcb->listen_pcb = pcb - tcps;
    new_pcb->err = 0;

    uint16_t win = sizeof(new_pcb->rx_buf);
    send_tcp(src_ip, new_pcb->local_port, new_pcb->remote_port, new_pcb->seq, new_pcb->ack, 0x12, NULL, 0, win, NULL, 0, 0);
    new_pcb->seq++;
    return;
  }

  if (pcb->state == 3 || pcb->state == 4 || pcb->state == 5 ||
      pcb->state == 6) {
    if (payload_len > 0) {
      if (seq == pcb->ack) {
          int space = sizeof(pcb->rx_buf) - pcb->rx_len;
          int copy = payload_len < space ? payload_len : space;
          if (copy > 0) {
							uint64_t rflags = arch_save_flags();
              memcpy(pcb->rx_buf + pcb->rx_len, payload, copy);
              pcb->rx_len += copy;
              pcb->ack += copy;
							arch_restore_flags(rflags);
          }
      } else {
      }
      
      uint16_t win = sizeof(pcb->rx_buf) - pcb->rx_len;
      send_tcp(src_ip, pcb->local_port, pcb->remote_port, pcb->seq, pcb->ack, 0x10, NULL, 0, win, NULL, 0, 0);
    }
    
    if (flags & 0x01) {
      pcb->ack++;
      uint16_t win = sizeof(pcb->rx_buf) - pcb->rx_len;
      send_tcp(src_ip, pcb->local_port, pcb->remote_port, pcb->seq, pcb->ack, 0x10, NULL, 0, win, NULL, 0, 0);
      if (pcb->state == 3)
        pcb->state = 4;
      else if (pcb->state == 5)
        pcb->state = 6;
    }
  }
}

void tcp_input(uint8_t *tcp, int len, uint32_t src_ip, uint32_t dst_ip) {
  uint64_t flags;
  spin_lock_irqsave(&tcp_lock, &flags);
  tcp_input_inner(tcp, len, src_ip, dst_ip);
  spin_unlock_irqrestore(&tcp_lock, flags);
}

int tcp_listen(uint16_t port) {
  uint64_t flags;
  spin_lock_irqsave(&tcp_lock, &flags);
  for (int i = 0; i < MAX_TCP; i++) {
    if (!tcps[i].used) {
      tcps[i].used = 1;
      tcps[i].state = 1;
      tcps[i].local_port = port;
      tcps[i].local_ip = my_ip;
      tcps[i].rx_len = 0;
      tcps[i].listen_pcb = -1;
      tcps[i].err = 0;
      spin_unlock_irqrestore(&tcp_lock, flags);
      return i;
    }
  }
  spin_unlock_irqrestore(&tcp_lock, flags);
  return -1;
}

int tcp_connect(uint32_t dst_ip, uint16_t dst_port, uint16_t local_port) {
  tcp_prepare_arp(dst_ip);
  uint64_t flags;
  spin_lock_irqsave(&tcp_lock, &flags);
  int new_idx = -1;
  for (int i = 0; i < MAX_TCP; i++) {
    if (!tcps[i].used) {
      new_idx = i;
      break;
    }
  }
  if (new_idx == -1) {
    spin_unlock_irqrestore(&tcp_lock, flags);
    return -ENOMEM;
  }

  if (local_port) {
    for (int i = 0; i < MAX_TCP; i++) {
      if (tcps[i].used && tcps[i].local_port == local_port) {
        spin_unlock_irqrestore(&tcp_lock, flags);
        return -EADDRINUSE;
      }
    }
  } else {
    for (int tries = 0; tries < 16384; tries++) {
      uint16_t p = ephemeral_port++;
      if (ephemeral_port < 49152)
        ephemeral_port = 49152;
      int used = 0;
      for (int i = 0; i < MAX_TCP; i++) {
        if (tcps[i].used && tcps[i].local_port == p) {
          used = 1;
          break;
        }
      }
      if (!used) {
        local_port = p;
        break;
      }
    }
    if (!local_port) {
      spin_unlock_irqrestore(&tcp_lock, flags);
      return -EADDRNOTAVAIL;
    }
  }

  struct tcp_pcb *pcb = &tcps[new_idx];
  pcb->used = 1;
  pcb->state = 2;
  pcb->local_ip = my_ip;
  pcb->local_port = local_port;
  pcb->remote_ip = dst_ip;
  pcb->remote_port = dst_port;
  pcb->seq = 5000 + new_idx;
  pcb->ack = 0;
  pcb->rx_len = 0;
  pcb->listen_pcb = -1;
  pcb->err = 0;

  uint16_t win = sizeof(pcb->rx_buf);
  uint8_t mss_opt[4] = {2, 4, 0x05, 0xB4};
  send_tcp(dst_ip, pcb->local_port, dst_port, pcb->seq, 0, 0x02, NULL, 0, win,
           mss_opt, 4, 0);
  pcb->seq++;
  spin_unlock_irqrestore(&tcp_lock, flags);
  return new_idx;
}

extern int signal_interrupt(void);

int tcp_get_status(int pcb_idx, int *state, int *err, int *rx_len, int *used) {
  if (pcb_idx < 0 || pcb_idx >= MAX_TCP)
    return -EINVAL;
  uint64_t flags;
  spin_lock_irqsave(&tcp_lock, &flags);
  if (state)
    *state = tcps[pcb_idx].state;
  if (err)
    *err = tcps[pcb_idx].err;
  if (rx_len)
    *rx_len = tcps[pcb_idx].rx_len;
  if (used)
    *used = tcps[pcb_idx].used;
  spin_unlock_irqrestore(&tcp_lock, flags);
  return 0;
}

int tcp_take_error(int pcb_idx) {
  if (pcb_idx < 0 || pcb_idx >= MAX_TCP)
    return 0;
  uint64_t flags;
  spin_lock_irqsave(&tcp_lock, &flags);
  int err = tcps[pcb_idx].err;
  tcps[pcb_idx].err = 0;
  spin_unlock_irqrestore(&tcp_lock, flags);
  return err;
}

int tcp_wait_connect(int pcb_idx) {
  if (pcb_idx < 0 || pcb_idx >= MAX_TCP)
    return -EINVAL;
  uint64_t deadline = clock_monotonic_ns() + 5000000000ULL;
  for (;;) {
    int state = 0, err = 0, used = 0;
    tcp_get_status(pcb_idx, &state, &err, NULL, &used);
    if (used && state == 3)
      return 0;
    if (!used || state == 0)
      return err ? -err : -ECONNREFUSED;
    net_poll_rx();
    if (signal_interrupt())
      return -EINTR;
    if (clock_monotonic_ns() >= deadline)
      return -ETIMEDOUT;
    yield();
  }
}

int tcp_accept(int listen_pcb_idx) {
  while (1) {
    net_poll_rx();
    for (int i = 0; i < MAX_TCP; i++) {
      uint64_t flags;
      spin_lock_irqsave(&tcp_lock, &flags);
      int found = tcps[i].used && tcps[i].listen_pcb == listen_pcb_idx &&
                  (tcps[i].state == 3 || tcps[i].state == 4);
      if (found)
        tcps[i].listen_pcb = -1;
      spin_unlock_irqrestore(&tcp_lock, flags);
      if (found)
        return i;
    }
    if (signal_interrupt()) return -EINTR;
    yield();
  }
}

int tcp_local_port(int pcb_idx) {
  if (pcb_idx < 0 || pcb_idx >= MAX_TCP)
    return -1;
  uint64_t flags;
  spin_lock_irqsave(&tcp_lock, &flags);
  int port = tcps[pcb_idx].used ? (int)tcps[pcb_idx].local_port : -1;
  spin_unlock_irqrestore(&tcp_lock, flags);
  return port;
}

int tcp_peer(int pcb_idx, uint32_t *ip, uint16_t *port) {
  if (pcb_idx < 0 || pcb_idx >= MAX_TCP)
    return -1;
  uint64_t flags;
  spin_lock_irqsave(&tcp_lock, &flags);
  if (!tcps[pcb_idx].used) {
    spin_unlock_irqrestore(&tcp_lock, flags);
    return -1;
  }
  if (ip)
    *ip = tcps[pcb_idx].remote_ip;
  if (port)
    *port = tcps[pcb_idx].remote_port;
  spin_unlock_irqrestore(&tcp_lock, flags);
  return 0;
}

int tcp_readable(int pcb_idx) {
  if (pcb_idx < 0 || pcb_idx >= MAX_TCP)
    return 0;
  uint64_t flags;
  int r;
  spin_lock_irqsave(&tcp_lock, &flags);
  r = tcps[pcb_idx].used &&
      (tcps[pcb_idx].rx_len > 0 || tcps[pcb_idx].err ||
       tcps[pcb_idx].state == 4 || tcps[pcb_idx].state == 6 ||
       tcps[pcb_idx].state == 0);
  spin_unlock_irqrestore(&tcp_lock, flags);
  return r;
}

int tcp_writable(int pcb_idx) {
  if (pcb_idx < 0 || pcb_idx >= MAX_TCP)
    return 0;
  uint64_t flags;
  int r;
  spin_lock_irqsave(&tcp_lock, &flags);
  r = tcps[pcb_idx].used && !tcps[pcb_idx].err &&
      (tcps[pcb_idx].state == 3 || tcps[pcb_idx].state == 4);
  spin_unlock_irqrestore(&tcp_lock, flags);
  return r;
}

int tcp_listen_readable(int pcb_idx) {
  if (pcb_idx < 0 || pcb_idx >= MAX_TCP)
    return 0;
  uint64_t flags;
  int r = 0;
  spin_lock_irqsave(&tcp_lock, &flags);
  for (int i = 0; i < MAX_TCP; i++) {
    if (tcps[i].used && tcps[i].listen_pcb == pcb_idx &&
        (tcps[i].state == 3 || tcps[i].state == 4)) {
      r = 1;
      break;
    }
  }
  spin_unlock_irqrestore(&tcp_lock, flags);
  return r;
}

static int tcp_read_ex_impl(int pcb_idx, void *buf, int len, int nonblock,
                            uint64_t deadline_ns, int peek) {
  if (pcb_idx < 0 || pcb_idx >= MAX_TCP)
    return -EINVAL;
  if (len == 0)
    return 0;

  for (;;) {
    uint64_t flags;
    spin_lock_irqsave(&tcp_lock, &flags);
    int used = tcps[pcb_idx].used;
    int have = tcps[pcb_idx].rx_len;
    int state = tcps[pcb_idx].state;
    int err = tcps[pcb_idx].err;
    spin_unlock_irqrestore(&tcp_lock, flags);
    if (have > 0)
      break;
    if (!used)
      return err ? -err : -ENOTCONN;
    if (err)
      return -err;
    if (state == 4 || state == 6 || state == 0)
      return 0;
    if (nonblock)
      return -EAGAIN;
    if (signal_interrupt())
      return -EINTR;
    if (deadline_ns && clock_monotonic_ns() >= deadline_ns)
      return -EAGAIN;
    net_poll_rx();
    yield();
  }

  uint64_t flags;
  spin_lock_irqsave(&tcp_lock, &flags);
  if (tcps[pcb_idx].rx_len == 0) {
    int err = tcps[pcb_idx].err;
    int used = tcps[pcb_idx].used;
    spin_unlock_irqrestore(&tcp_lock, flags);
    if (err)
      return -err;
    return used ? 0 : -ENOTCONN;
  }
  int copy = tcps[pcb_idx].rx_len < len ? tcps[pcb_idx].rx_len : len;
  memcpy(buf, tcps[pcb_idx].rx_buf, copy);
  if (!peek) {
    memmove(tcps[pcb_idx].rx_buf, tcps[pcb_idx].rx_buf + copy,
            tcps[pcb_idx].rx_len - copy);
    tcps[pcb_idx].rx_len -= copy;
  }
  spin_unlock_irqrestore(&tcp_lock, flags);
  return copy;
}

int tcp_read_ex(int pcb_idx, void *buf, int len, int nonblock,
                uint64_t deadline_ns) {
  return tcp_read_ex_impl(pcb_idx, buf, len, nonblock, deadline_ns, 0);
}

int tcp_peek_ex(int pcb_idx, void *buf, int len, int nonblock,
                uint64_t deadline_ns) {
  return tcp_read_ex_impl(pcb_idx, buf, len, nonblock, deadline_ns, 1);
}

int tcp_read(int pcb_idx, void *buf, int len) {
  return tcp_read_ex(pcb_idx, buf, len, 0, 0);
}

int tcp_write_ex(int pcb_idx, void *buf, int len, int nonblock,
                 uint64_t deadline_ns) {
  if (pcb_idx < 0 || pcb_idx >= MAX_TCP || len < 0)
    return -EINVAL;
  if (len == 0)
    return 0;
  if (!buf)
    return -EFAULT;

  uint8_t *data = (uint8_t *)buf;
  int sent = 0;
  while (sent < len) {
    uint64_t flags;
    spin_lock_irqsave(&tcp_lock, &flags);
    struct tcp_pcb *pcb = &tcps[pcb_idx];
    if (!pcb->used) {
      int err = pcb->err;
      spin_unlock_irqrestore(&tcp_lock, flags);
      return sent > 0 ? sent : (err ? -err : -ENOTCONN);
    }
    if (pcb->err) {
      int err = pcb->err;
      spin_unlock_irqrestore(&tcp_lock, flags);
      return sent > 0 ? sent : -err;
    }
    if (pcb->state == 2) {
      spin_unlock_irqrestore(&tcp_lock, flags);
      if (nonblock)
        return sent > 0 ? sent : -EAGAIN;
      if (signal_interrupt())
        return sent > 0 ? sent : -EINTR;
      if (deadline_ns && clock_monotonic_ns() >= deadline_ns)
        return sent > 0 ? sent : -EAGAIN;
      net_poll_rx();
      yield();
      continue;
    }
    if (pcb->state != 3 && pcb->state != 4) {
      int epipe = pcb->state == 5 || pcb->state == 6;
      spin_unlock_irqrestore(&tcp_lock, flags);
      return sent > 0 ? sent : (epipe ? -EPIPE : -ENOTCONN);
    }
    uint32_t rip = pcb->remote_ip;
    spin_unlock_irqrestore(&tcp_lock, flags);

    tcp_prepare_arp(rip);

    spin_lock_irqsave(&tcp_lock, &flags);
    pcb = &tcps[pcb_idx];
    if (!pcb->used || pcb->err ||
        (pcb->state != 3 && pcb->state != 4)) {
      int err = pcb->err;
      int epipe = pcb->state == 5 || pcb->state == 6;
      spin_unlock_irqrestore(&tcp_lock, flags);
      return sent > 0 ? sent : (err ? -err : (epipe ? -EPIPE : -ENOTCONN));
    }
    int chunk = len - sent;
    if (chunk > TCP_MSS)
      chunk = TCP_MSS;
    uint16_t win = sizeof(pcb->rx_buf) - pcb->rx_len;
    if (send_tcp(pcb->remote_ip, pcb->local_port, pcb->remote_port, pcb->seq,
                 pcb->ack, 0x18, data + sent, chunk, win, NULL, 0, 0) < 0) {
      spin_unlock_irqrestore(&tcp_lock, flags);
      return sent > 0 ? sent : -EIO;
    }
    pcb->seq += chunk;
    spin_unlock_irqrestore(&tcp_lock, flags);
    sent += chunk;
  }
  return sent;
}

int tcp_write(int pcb_idx, void *buf, int len) {
  return tcp_write_ex(pcb_idx, buf, len, 0, 0);
}

int tcp_shutdown(int pcb_idx, int how) {
  if (pcb_idx < 0 || pcb_idx >= MAX_TCP)
    return -ENOTCONN;
  uint64_t flags;
  spin_lock_irqsave(&tcp_lock, &flags);
  struct tcp_pcb *pcb = &tcps[pcb_idx];
  if (!pcb->used || (pcb->state != 3 && pcb->state != 4 &&
                     pcb->state != 5 && pcb->state != 6)) {
    spin_unlock_irqrestore(&tcp_lock, flags);
    return -ENOTCONN;
  }
  if (how == 0) {
    spin_unlock_irqrestore(&tcp_lock, flags);
    return 0;
  }
  if (pcb->state == 5 || pcb->state == 6) {
    spin_unlock_irqrestore(&tcp_lock, flags);
    return 0;
  }
  uint32_t rip = pcb->remote_ip;
  uint16_t lp = pcb->local_port;
  uint16_t rp = pcb->remote_port;
  uint32_t seq = pcb->seq;
  uint32_t ack = pcb->ack;
  uint16_t win = sizeof(pcb->rx_buf) - pcb->rx_len;
  pcb->seq++;
  pcb->state = pcb->state == 4 ? 6 : 5;
  spin_unlock_irqrestore(&tcp_lock, flags);
  send_tcp(rip, lp, rp, seq, ack, 0x11, NULL, 0, win, NULL, 0, 1);
  return 0;
}

void tcp_close(int pcb_idx) {
  if (pcb_idx < 0 || pcb_idx >= MAX_TCP)
    return;
  uint64_t flags;
  spin_lock_irqsave(&tcp_lock, &flags);
  int need_fin = tcps[pcb_idx].used &&
                 (tcps[pcb_idx].state == 3 || tcps[pcb_idx].state == 4);
  uint32_t rip = tcps[pcb_idx].remote_ip;
  spin_unlock_irqrestore(&tcp_lock, flags);
  if (need_fin)
    tcp_prepare_arp(rip);
  spin_lock_irqsave(&tcp_lock, &flags);
  struct tcp_pcb *pcb = &tcps[pcb_idx];
  if (pcb->used) {
    if (pcb->state == 3 || pcb->state == 4) {
      uint16_t win = sizeof(pcb->rx_buf) - pcb->rx_len;
      send_tcp(pcb->remote_ip, pcb->local_port, pcb->remote_port, pcb->seq,
               pcb->ack, 0x11, NULL, 0, win, NULL, 0, 0);
      pcb->seq++;
    }
    pcb->used = 0;
    pcb->state = 0;
    pcb->err = 0;
  }
  spin_unlock_irqrestore(&tcp_lock, flags);
}
#endif
