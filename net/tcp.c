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

#define MAX_TCP 32
#define TCP_MSS 1460
#define RX_RING 32768
#define RX_WINDOW 16384
#define RX_MASK (RX_RING - 1)
#define TX_BUF_SIZE 32768
#define TCP_RTO_NS 300000000ULL
#define TCP_RTO_MAX_NS 5000000000ULL
#define TCP_CLOSE_LINGER_NS 3000000000ULL

struct tcp_pcb {
  uint32_t local_ip, remote_ip;
  uint16_t local_port, remote_port;
  uint32_t snd_una, snd_nxt;
  uint32_t rcv_nxt, rcv_app;
  uint16_t snd_wnd;
  uint16_t mss;
  uint8_t state;
  uint8_t rx_valid[RX_RING / 8];
  uint8_t rx_ring[RX_RING];
  uint8_t tx_buf[TX_BUF_SIZE];
  int tx_len;
  int used;
  int listen_pcb;
  int err;
  int fin_pending;
  int fin_sent;
  int fin_acked;
  int probe_sent;
  int remote_fin;
  int peer_fin_pending;
  uint32_t peer_fin_seq;
  uint64_t rto_ns;
  uint64_t retx_deadline_ns;
  int timer_active;
  int rtx_count;
  int dup_acks;
  int closed;
  uint64_t close_deadline_ns;
};

static struct tcp_pcb tcps[MAX_TCP];
static spinlock_t tcp_lock = SPINLOCK_INIT;
static uint16_t ephemeral_port = 49152;
static uint32_t isn_counter = 100000;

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

static uint16_t tcp_option_mss(uint8_t *tcp, int data_off) {
  int i = 20;
  uint16_t mss = 0;
  while (i < data_off) {
    uint8_t kind = tcp[i];
    if (kind == 0)
      break;
    if (kind == 1) {
      i++;
      continue;
    }
    if (i + 1 >= data_off)
      break;
    uint8_t opt_len = tcp[i + 1];
    if (opt_len < 2 || i + opt_len > data_off)
      break;
    if (kind == 2 && opt_len == 4) {
      uint16_t v = (uint16_t)((tcp[i + 2] << 8) | tcp[i + 3]);
      if (v)
        mss = v;
    }
    i += opt_len;
  }
  if (!mss)
    return TCP_MSS;
  if (mss < 536)
    mss = 536;
  if (mss > TCP_MSS)
    mss = TCP_MSS;
  return mss;
}

static uint32_t tcp_next_isn(void) {
  isn_counter += 64000;
  return isn_counter;
}

static void tcp_reset_pcb(struct tcp_pcb *pcb) {
  memset(pcb, 0, sizeof(*pcb));
  pcb->listen_pcb = -1;
  pcb->mss = TCP_MSS;
  pcb->rto_ns = TCP_RTO_NS;
}

static void tcp_free_pcb_locked(struct tcp_pcb *pcb) {
  pcb->used = 0;
  pcb->state = 0;
  pcb->err = 0;
  pcb->timer_active = 0;
  pcb->fin_pending = 0;
  pcb->fin_sent = 0;
  pcb->fin_acked = 0;
  pcb->probe_sent = 0;
  pcb->remote_fin = 0;
  pcb->peer_fin_pending = 0;
  pcb->tx_len = 0;
  pcb->closed = 0;
  pcb->dup_acks = 0;
  pcb->listen_pcb = -1;
}

static int tcp_closed_complete_locked(struct tcp_pcb *pcb, uint64_t now) {
  if (!pcb->closed)
    return 0;
  if (pcb->state < 3 || pcb->state > 6)
    return 1;
  if (pcb->fin_acked && pcb->remote_fin)
    return 1;
  if (now >= pcb->close_deadline_ns)
    return 1;
  return 0;
}

static int tcp_alloc_pcb_locked(void) {
  for (int i = 0; i < MAX_TCP; i++) {
    if (!tcps[i].used)
      return i;
  }
  uint64_t now = clock_monotonic_ns();
  for (int i = 0; i < MAX_TCP; i++) {
    if (tcps[i].used &&
        tcp_closed_complete_locked(&tcps[i], now)) {
      tcp_free_pcb_locked(&tcps[i]);
      return i;
    }
  }
  return -1;
}

static int rx_valid_test(struct tcp_pcb *pcb, uint32_t idx) {
  return (pcb->rx_valid[idx >> 3] >> (idx & 7)) & 1;
}

static void rx_valid_set(struct tcp_pcb *pcb, uint32_t idx) {
  pcb->rx_valid[idx >> 3] |= (uint8_t)(1U << (idx & 7));
}

static void rx_valid_clear(struct tcp_pcb *pcb, uint32_t idx) {
  pcb->rx_valid[idx >> 3] &= (uint8_t)~(1U << (idx & 7));
}

static uint32_t tcp_rx_avail(struct tcp_pcb *pcb) {
  uint32_t used = pcb->rcv_nxt - pcb->rcv_app;
  if (pcb->remote_fin && used > 0)
    used--;
  return used;
}

static uint16_t tcp_rx_window(struct tcp_pcb *pcb) {
  uint32_t used = tcp_rx_avail(pcb);
  if (used >= RX_WINDOW)
    return 0;
  return (uint16_t)(RX_WINDOW - used);
}

static void tcp_send_ack_locked(struct tcp_pcb *pcb) {
  send_tcp(pcb->remote_ip, pcb->local_port, pcb->remote_port, pcb->snd_nxt,
           pcb->rcv_nxt, 0x10, NULL, 0, tcp_rx_window(pcb), NULL, 0, 0);
}

static void tcp_drain_rx_locked(struct tcp_pcb *pcb) {
  for (;;) {
    if (pcb->peer_fin_pending && !pcb->remote_fin &&
        pcb->rcv_nxt == pcb->peer_fin_seq) {
      pcb->rcv_nxt++;
      pcb->remote_fin = 1;
      pcb->peer_fin_pending = 0;
      if (pcb->state == 3)
        pcb->state = 4;
      else if (pcb->state == 5)
        pcb->state = 6;
      break;
    }
    uint32_t idx = pcb->rcv_nxt & RX_MASK;
    if (!rx_valid_test(pcb, idx))
      break;
    rx_valid_clear(pcb, idx);
    pcb->rcv_nxt++;
  }
}

static void tcp_receive_data_locked(struct tcp_pcb *pcb, uint32_t seq,
                                    const uint8_t *data, int len) {
  if (len <= 0)
    return;
  uint32_t used = tcp_rx_avail(pcb);
  uint32_t win = used < RX_WINDOW ? RX_WINDOW - used : 0;
  int32_t off = (int32_t)(seq - pcb->rcv_nxt);
  int start = 0;
  if (off < 0) {
    if (off <= -len)
      return;
    start = -off;
    off = 0;
  }
  if ((uint32_t)off >= win)
    return;
  int end = len;
  if ((uint32_t)(off + end) > win)
    end = (int)(win - (uint32_t)off);
  for (int i = start; i < end; i++) {
    uint32_t s = seq + (uint32_t)i;
    if (pcb->peer_fin_pending && !pcb->remote_fin &&
        (int32_t)(s - pcb->peer_fin_seq) >= 0)
      continue;
    uint32_t idx = s & RX_MASK;
    if (!rx_valid_test(pcb, idx)) {
      pcb->rx_ring[idx] = data[i];
      rx_valid_set(pcb, idx);
    }
  }
  tcp_drain_rx_locked(pcb);
}

static int tcp_process_rx_locked(struct tcp_pcb *pcb, uint32_t seq,
                                 uint8_t flags, uint8_t *payload,
                                 int payload_len) {
  int need_ack = 0;
  if (payload_len > 0) {
    if (!pcb->remote_fin)
      tcp_receive_data_locked(pcb, seq, payload, payload_len);
    need_ack = 1;
  }
  if (flags & 0x01) {
    if (!pcb->remote_fin) {
      uint32_t fin_seq = seq + (uint32_t)payload_len;
      if (!pcb->peer_fin_pending) {
        uint32_t win = tcp_rx_window(pcb);
        int32_t off = (int32_t)(fin_seq - pcb->rcv_nxt);
        if (off >= 0 && (uint32_t)off <= win) {
          pcb->peer_fin_pending = 1;
          pcb->peer_fin_seq = fin_seq;
        }
      }
      tcp_drain_rx_locked(pcb);
    }
    need_ack = 1;
  }
  return need_ack;
}

static void tcp_send_syn_locked(struct tcp_pcb *pcb) {
  uint8_t mss_opt[4] = {2, 4, (uint8_t)(TCP_MSS >> 8),
                        (uint8_t)(TCP_MSS & 0xFF)};
  uint16_t win = tcp_rx_window(pcb);
  if (pcb->listen_pcb < 0)
    send_tcp(pcb->remote_ip, pcb->local_port, pcb->remote_port, pcb->snd_una,
             0, 0x02, NULL, 0, win, mss_opt, 4, 0);
  else
    send_tcp(pcb->remote_ip, pcb->local_port, pcb->remote_port, pcb->snd_una,
             pcb->rcv_nxt, 0x12, NULL, 0, win, mss_opt, 4, 0);
}

static void tcp_retransmit_locked(struct tcp_pcb *pcb, int fast) {
  if (pcb->state == 2) {
    tcp_send_syn_locked(pcb);
    return;
  }
  if (pcb->state < 3 || pcb->state > 6)
    return;
  uint32_t in_flight = pcb->snd_nxt - pcb->snd_una;
  if ((int32_t)in_flight <= 0)
    return;
  int data_len = pcb->fin_sent
                     ? pcb->tx_len
                     : ((int)in_flight < pcb->tx_len ? (int)in_flight
                                                     : pcb->tx_len);
  if (data_len < 0)
    data_len = 0;
  int send_len = data_len;
  if (fast && send_len > pcb->mss)
    send_len = pcb->mss;
  int off = 0;
  while (off < send_len) {
    int chunk = send_len - off;
    if (chunk > pcb->mss)
      chunk = pcb->mss;
    if (send_tcp(pcb->remote_ip, pcb->local_port, pcb->remote_port,
                 pcb->snd_una + (uint32_t)off, pcb->rcv_nxt, 0x18,
                 pcb->tx_buf + off, chunk, tcp_rx_window(pcb), NULL, 0,
                 0) < 0)
      break;
    off += chunk;
  }
  if ((!fast || send_len == 0) && pcb->fin_sent &&
      in_flight > (uint32_t)pcb->tx_len) {
    send_tcp(pcb->remote_ip, pcb->local_port, pcb->remote_port,
             pcb->snd_una + (uint32_t)pcb->tx_len, pcb->rcv_nxt, 0x11, NULL,
             0, tcp_rx_window(pcb), NULL, 0, 0);
  }
}

static void tcp_flush_locked(struct tcp_pcb *pcb, uint64_t now) {
  uint32_t in_flight = pcb->snd_nxt - pcb->snd_una;
  if ((int32_t)in_flight < 0)
    in_flight = 0;
  if (!pcb->fin_sent && pcb->tx_len > 0 &&
      (pcb->state == 3 || pcb->state == 4)) {
    uint32_t wnd = pcb->snd_wnd;
    while (in_flight < (uint32_t)pcb->tx_len && in_flight < wnd) {
      uint32_t chunk = (uint32_t)pcb->tx_len - in_flight;
      if (chunk > pcb->mss)
        chunk = pcb->mss;
      if (chunk > wnd - in_flight)
        chunk = wnd - in_flight;
      if (send_tcp(pcb->remote_ip, pcb->local_port, pcb->remote_port,
                   pcb->snd_una + in_flight, pcb->rcv_nxt, 0x18,
                   pcb->tx_buf + in_flight, (int)chunk, tcp_rx_window(pcb),
                   NULL, 0, 0) < 0)
        break;
      pcb->probe_sent = 0;
      pcb->snd_nxt = pcb->snd_una + in_flight + chunk;
      in_flight += chunk;
    }
  }
  if (pcb->fin_pending && !pcb->fin_sent &&
      (pcb->state == 3 || pcb->state == 4)) {
    in_flight = pcb->snd_nxt - pcb->snd_una;
    if ((int32_t)in_flight < 0)
      in_flight = 0;
    if (in_flight >= (uint32_t)pcb->tx_len &&
        in_flight < (uint32_t)pcb->snd_wnd) {
      if (send_tcp(pcb->remote_ip, pcb->local_port, pcb->remote_port,
                   pcb->snd_nxt, pcb->rcv_nxt, 0x11, NULL, 0,
                   tcp_rx_window(pcb), NULL, 0, 0) >= 0) {
        pcb->probe_sent = 0;
        pcb->snd_nxt++;
        pcb->fin_sent = 1;
        if (pcb->state == 3)
          pcb->state = 5;
        else
          pcb->state = 6;
      }
    }
  }
  in_flight = pcb->snd_nxt - pcb->snd_una;
  int outstanding = (int32_t)in_flight > 0;
  int unsent = pcb->tx_len > (int32_t)in_flight;
  int waiting_fin = pcb->fin_pending && !pcb->fin_sent;
  if (pcb->state >= 2 && pcb->state <= 6 &&
      (outstanding || unsent || waiting_fin)) {
    if (!pcb->timer_active) {
      pcb->timer_active = 1;
      pcb->retx_deadline_ns = now + pcb->rto_ns;
    }
  } else {
    pcb->timer_active = 0;
  }
}

void tcp_timer_poll(void) {
  uint64_t now = clock_monotonic_ns();
  uint64_t flags;
  spin_lock_irqsave(&tcp_lock, &flags);
  for (int i = 0; i < MAX_TCP; i++) {
    struct tcp_pcb *pcb = &tcps[i];
    if (!pcb->used)
      continue;
    if (tcp_closed_complete_locked(pcb, now)) {
      tcp_free_pcb_locked(pcb);
      continue;
    }
    if (!pcb->timer_active)
      continue;
    if (now < pcb->retx_deadline_ns)
      continue;
    if (pcb->state == 0 || pcb->state == 1) {
      pcb->timer_active = 0;
      continue;
    }
    if (pcb->state == 2) {
      tcp_retransmit_locked(pcb, 0);
      pcb->rtx_count++;
    } else if (pcb->state >= 3 && pcb->state <= 6) {
      uint32_t in_flight = pcb->snd_nxt - pcb->snd_una;
      int outstanding = (int32_t)in_flight > 0;
      int unsent = pcb->tx_len > (int32_t)in_flight;
      int waiting_fin = pcb->fin_pending && !pcb->fin_sent;
      if (!outstanding && !unsent && !waiting_fin) {
        pcb->timer_active = 0;
        continue;
      }
      if (outstanding) {
        tcp_retransmit_locked(pcb, 0);
        pcb->rtx_count++;
      } else {
        if (waiting_fin || (unsent && pcb->snd_wnd > 0))
          tcp_flush_locked(pcb, now);
        in_flight = pcb->snd_nxt - pcb->snd_una;
        if ((int32_t)in_flight <= 0 &&
            (pcb->tx_len > 0 ||
             (pcb->fin_pending && !pcb->fin_sent))) {
          if (pcb->tx_len > 0) {
            if (send_tcp(pcb->remote_ip, pcb->local_port, pcb->remote_port,
                         pcb->snd_nxt, pcb->rcv_nxt, 0x18, pcb->tx_buf, 1,
                         tcp_rx_window(pcb), NULL, 0, 0) >= 0)
              pcb->probe_sent = 1;
          } else {
            tcp_send_ack_locked(pcb);
          }
        }
      }
    } else {
      pcb->timer_active = 0;
      continue;
    }
    if (pcb->rto_ns < TCP_RTO_MAX_NS) {
      pcb->rto_ns *= 2;
      if (pcb->rto_ns > TCP_RTO_MAX_NS)
        pcb->rto_ns = TCP_RTO_MAX_NS;
    }
    pcb->retx_deadline_ns = now + pcb->rto_ns;
    pcb->timer_active = 1;
  }
  spin_unlock_irqrestore(&tcp_lock, flags);
}

static void tcp_input_inner(uint8_t *tcp, int len, uint32_t src_ip,
                            uint32_t dst_ip) {
  if (len < 20)
    return;
  int data_off = (tcp[12] >> 4) * 4;
  if (data_off < 20 || data_off > len || data_off > 60)
    return;
  if (tcp_checksum(src_ip, dst_ip, tcp, len) != 0)
    return;

  uint16_t src_port = (uint16_t)((tcp[0] << 8) | tcp[1]);
  uint16_t dst_port = (uint16_t)((tcp[2] << 8) | tcp[3]);
  uint32_t seq = swap32(*(uint32_t *)(tcp + 4));
  uint32_t ack_num = swap32(*(uint32_t *)(tcp + 8));
  uint8_t flags = tcp[13];
  uint16_t window = (uint16_t)((tcp[14] << 8) | tcp[15]);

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
    struct tcp_pcb *listen = NULL;
    for (int i = 0; i < MAX_TCP; i++) {
      if (tcps[i].used && tcps[i].state == 1 &&
          tcps[i].local_port == dst_port) {
        listen = &tcps[i];
        break;
      }
    }
    if (!listen)
      return;
    if (flags & 0x04)
      return;
    if ((flags & 0x02) && !(flags & 0x10)) {
      int new_idx = tcp_alloc_pcb_locked();
      if (new_idx < 0)
        return;
      struct tcp_pcb *np = &tcps[new_idx];
      tcp_reset_pcb(np);
      np->used = 1;
      np->state = 2;
      np->local_ip = listen->local_ip;
      np->local_port = listen->local_port;
      np->remote_ip = src_ip;
      np->remote_port = src_port;
      np->snd_una = tcp_next_isn();
      np->snd_nxt = np->snd_una;
      np->rcv_nxt = seq + 1;
      np->rcv_app = np->rcv_nxt;
      np->snd_wnd = window;
      np->mss = tcp_option_mss(tcp, data_off);
      np->listen_pcb = (int)(listen - tcps);
      tcp_send_syn_locked(np);
      np->snd_nxt++;
      np->timer_active = 1;
      np->retx_deadline_ns = clock_monotonic_ns() + np->rto_ns;
    } else if (flags & 0x10) {
      send_tcp(src_ip, listen->local_port, src_port, ack_num, 0, 0x04, NULL, 0,
               0, NULL, 0, 0);
    }
    return;
  }

  if (flags & 0x04) {
    int acceptable = 0;
    if (pcb->state == 2 && pcb->listen_pcb < 0) {
      if ((flags & 0x10) && ack_num == pcb->snd_nxt)
        acceptable = 1;
    } else {
      uint16_t win = tcp_rx_window(pcb);
      uint32_t off = seq - pcb->rcv_nxt;
      if (seq == pcb->rcv_nxt)
        acceptable = 1;
      else if ((int32_t)off > 0 && (uint32_t)off < (uint32_t)(win ? win : 1))
        acceptable = 1;
    }
    if (!acceptable)
      return;
    if (pcb->closed || pcb->listen_pcb >= 0) {
      tcp_free_pcb_locked(pcb);
    } else {
      pcb->err = pcb->state == 2 ? ECONNREFUSED : ECONNRESET;
      pcb->state = 0;
      pcb->timer_active = 0;
      pcb->fin_pending = 0;
      pcb->fin_sent = 0;
      pcb->probe_sent = 0;
      pcb->tx_len = 0;
    }
    return;
  }

  if (pcb->state == 2) {
    if (pcb->listen_pcb < 0) {
      if ((flags & 0x12) == 0x12 && ack_num == pcb->snd_nxt) {
        pcb->mss = tcp_option_mss(tcp, data_off);
        pcb->snd_una = ack_num;
        pcb->snd_nxt = ack_num;
        pcb->snd_wnd = window;
        pcb->rcv_nxt = seq + 1;
        pcb->rcv_app = pcb->rcv_nxt;
        pcb->state = 3;
        pcb->err = 0;
        pcb->timer_active = 0;
        pcb->rto_ns = TCP_RTO_NS;
        pcb->rtx_count = 0;
        pcb->dup_acks = 0;
        uint32_t now = clock_monotonic_ns();
        uint8_t dflags = flags & (uint8_t)~0x02;
        int need_ack = 1;
        if (payload_len > 0 || (dflags & 0x01))
          need_ack |= tcp_process_rx_locked(pcb, seq + 1, dflags, payload,
                                            payload_len);
        tcp_flush_locked(pcb, now);
        if (need_ack)
          tcp_send_ack_locked(pcb);
      }
      return;
    }
    if ((flags & 0x02) && !(flags & 0x10)) {
      tcp_send_syn_locked(pcb);
      pcb->rto_ns = TCP_RTO_NS;
      pcb->retx_deadline_ns = clock_monotonic_ns() + pcb->rto_ns;
      pcb->timer_active = 1;
      return;
    }
    if (!(flags & 0x10) || ack_num != pcb->snd_nxt)
      return;
    pcb->snd_una = ack_num;
    pcb->snd_nxt = ack_num;
    pcb->snd_wnd = window;
    pcb->state = 3;
    pcb->err = 0;
    pcb->timer_active = 0;
    pcb->rto_ns = TCP_RTO_NS;
    pcb->rtx_count = 0;
    pcb->dup_acks = 0;
  }

  if (pcb->state < 3 || pcb->state > 6)
    return;

  uint32_t now = clock_monotonic_ns();
  int need_ack = 0;
  if (flags & 0x10) {
    if (pcb->probe_sent && ack_num == pcb->snd_nxt + 1) {
      pcb->snd_nxt++;
      pcb->probe_sent = 0;
    }
    if ((int32_t)(ack_num - pcb->snd_una) < 0 ||
        (int32_t)(ack_num - pcb->snd_nxt) > 0) {
      tcp_send_ack_locked(pcb);
      return;
    }
    int is_dup = (ack_num == pcb->snd_una && payload_len == 0 &&
                  !(flags & (0x02 | 0x01)) && window == pcb->snd_wnd &&
                  (int32_t)(pcb->snd_nxt - pcb->snd_una) > 0);
    if (ack_num != pcb->snd_una) {
      uint32_t delta = ack_num - pcb->snd_una;
      uint32_t data_ack = delta;
      if (data_ack > (uint32_t)pcb->tx_len)
        data_ack = (uint32_t)pcb->tx_len;
      if (data_ack > 0) {
        if ((int)data_ack < pcb->tx_len)
          memmove(pcb->tx_buf, pcb->tx_buf + data_ack,
                  (size_t)(pcb->tx_len - (int)data_ack));
        pcb->tx_len -= (int)data_ack;
      }
      if (pcb->fin_sent && delta > data_ack)
        pcb->fin_acked = 1;
      pcb->snd_una = ack_num;
      if ((int32_t)(pcb->snd_nxt - pcb->snd_una) < 0)
        pcb->snd_nxt = pcb->snd_una;
      pcb->dup_acks = 0;
      pcb->rto_ns = TCP_RTO_NS;
      pcb->rtx_count = 0;
      pcb->timer_active = 0;
    } else if (is_dup) {
      pcb->dup_acks++;
      if (pcb->dup_acks == 3) {
        tcp_retransmit_locked(pcb, 1);
        pcb->dup_acks = 0;
        pcb->rto_ns = TCP_RTO_NS;
        pcb->rtx_count = 0;
        pcb->timer_active = 0;
      }
    } else {
      pcb->dup_acks = 0;
    }
    pcb->snd_wnd = window;
  } else if (flags & 0x02) {
    need_ack = 1;
  }

  uint32_t dseq = seq + ((flags & 0x02) ? 1 : 0);
  if (flags & 0x02)
    need_ack = 1;
  if (payload_len > 0 || (flags & 0x01))
    need_ack |= tcp_process_rx_locked(pcb, dseq, flags, payload, payload_len);
  tcp_flush_locked(pcb, now);
  if (need_ack)
    tcp_send_ack_locked(pcb);
}

void tcp_input(uint8_t *tcp, int len, uint32_t src_ip, uint32_t dst_ip) {
  uint64_t flags;
  spin_lock_irqsave(&tcp_lock, &flags);
  tcp_input_inner(tcp, len, src_ip, dst_ip);
  spin_unlock_irqrestore(&tcp_lock, flags);
}

int tcp_listen(uint16_t port) {
  net_poll_rx();
  uint64_t flags;
  spin_lock_irqsave(&tcp_lock, &flags);
  int idx = tcp_alloc_pcb_locked();
  if (idx >= 0) {
    tcp_reset_pcb(&tcps[idx]);
    tcps[idx].used = 1;
    tcps[idx].state = 1;
    tcps[idx].local_port = port;
    tcps[idx].local_ip = my_ip;
    tcps[idx].listen_pcb = -1;
  }
  spin_unlock_irqrestore(&tcp_lock, flags);
  return idx;
}

int tcp_connect(uint32_t dst_ip, uint16_t dst_port, uint16_t local_port) {
  net_poll_rx();
  tcp_prepare_arp(dst_ip);
  uint64_t flags;
  spin_lock_irqsave(&tcp_lock, &flags);
  int new_idx = tcp_alloc_pcb_locked();
  if (new_idx < 0) {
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
  tcp_reset_pcb(pcb);
  pcb->used = 1;
  pcb->state = 2;
  pcb->local_ip = my_ip;
  pcb->local_port = local_port;
  pcb->remote_ip = dst_ip;
  pcb->remote_port = dst_port;
  pcb->snd_una = tcp_next_isn();
  pcb->snd_nxt = pcb->snd_una;
  pcb->listen_pcb = -1;
  tcp_send_syn_locked(pcb);
  pcb->snd_nxt++;
  pcb->timer_active = 1;
  pcb->retx_deadline_ns = clock_monotonic_ns() + pcb->rto_ns;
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
    *rx_len = (int)tcp_rx_avail(&tcps[pcb_idx]);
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
    if (used && state >= 3 && state <= 6)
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
    if (signal_interrupt())
      return -EINTR;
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
  struct tcp_pcb *pcb = &tcps[pcb_idx];
  r = pcb->used &&
      (tcp_rx_avail(pcb) > 0 || pcb->err ||
       pcb->state == 4 || pcb->state == 6 || pcb->state == 0);
  spin_unlock_irqrestore(&tcp_lock, flags);
  return r;
}

int tcp_writable(int pcb_idx) {
  if (pcb_idx < 0 || pcb_idx >= MAX_TCP)
    return 0;
  uint64_t flags;
  int r;
  spin_lock_irqsave(&tcp_lock, &flags);
  struct tcp_pcb *pcb = &tcps[pcb_idx];
  r = pcb->used && !pcb->err && !pcb->fin_pending && !pcb->fin_sent &&
      (pcb->state == 3 || pcb->state == 4);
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
    struct tcp_pcb *pcb = &tcps[pcb_idx];
    uint32_t avail = tcp_rx_avail(pcb);
    if (pcb->used && avail > 0) {
      uint32_t old_free = avail >= RX_WINDOW ? 0 : RX_WINDOW - avail;
      int copy = avail < (uint32_t)len ? (int)avail : len;
      uint32_t idx = pcb->rcv_app & RX_MASK;
      int first = copy;
      if ((uint32_t)first > RX_RING - idx)
        first = (int)(RX_RING - idx);
      memcpy(buf, pcb->rx_ring + idx, (size_t)first);
      if (copy > first)
        memcpy((uint8_t *)buf + first, pcb->rx_ring,
               (size_t)(copy - first));
      if (!peek) {
        pcb->rcv_app += (uint32_t)copy;
        uint32_t new_avail = tcp_rx_avail(pcb);
        uint32_t new_free = new_avail >= RX_WINDOW
                                ? 0
                                : RX_WINDOW - new_avail;
        if (pcb->state >= 3 && pcb->state <= 6 && new_free > old_free &&
            (old_free < (uint32_t)(2 * TCP_MSS) ||
             new_free - old_free >= (uint32_t)TCP_MSS))
          tcp_send_ack_locked(pcb);
      }
      spin_unlock_irqrestore(&tcp_lock, flags);
      return copy;
    }
    int used = pcb->used;
    int state = pcb->state;
    int err = pcb->err;
    spin_unlock_irqrestore(&tcp_lock, flags);
    if (err)
      return -err;
    if (!used)
      return -ENOTCONN;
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

  uint32_t rip = 0;
  uint64_t arp_flags;
  spin_lock_irqsave(&tcp_lock, &arp_flags);
  if (tcps[pcb_idx].used)
    rip = tcps[pcb_idx].remote_ip;
  spin_unlock_irqrestore(&tcp_lock, arp_flags);
  if (rip)
    tcp_prepare_arp(rip);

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
    if (pcb->state == 5 || pcb->state == 6 || pcb->fin_pending ||
        pcb->fin_sent) {
      spin_unlock_irqrestore(&tcp_lock, flags);
      return sent > 0 ? sent : -EPIPE;
    }
    if (pcb->state != 3 && pcb->state != 4) {
      spin_unlock_irqrestore(&tcp_lock, flags);
      return sent > 0 ? sent : -ENOTCONN;
    }
    int space = TX_BUF_SIZE - pcb->tx_len;
    if (space > 0) {
      int chunk = len - sent;
      if (chunk > space)
        chunk = space;
      memcpy(pcb->tx_buf + pcb->tx_len, data + sent, (size_t)chunk);
      pcb->tx_len += chunk;
      sent += chunk;
      tcp_flush_locked(pcb, clock_monotonic_ns());
      if (sent == len) {
        spin_unlock_irqrestore(&tcp_lock, flags);
        return sent;
      }
      spin_unlock_irqrestore(&tcp_lock, flags);
    } else {
      if (nonblock) {
        spin_unlock_irqrestore(&tcp_lock, flags);
        return sent > 0 ? sent : -EAGAIN;
      }
      if (signal_interrupt()) {
        spin_unlock_irqrestore(&tcp_lock, flags);
        return sent > 0 ? sent : -EINTR;
      }
      if (deadline_ns && clock_monotonic_ns() >= deadline_ns) {
        spin_unlock_irqrestore(&tcp_lock, flags);
        return sent > 0 ? sent : -EAGAIN;
      }
      spin_unlock_irqrestore(&tcp_lock, flags);
    }
    net_poll_rx();
    yield();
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
  uint32_t rip = 0;
  int need_arp = 0;
  spin_lock_irqsave(&tcp_lock, &flags);
  struct tcp_pcb *pcb = &tcps[pcb_idx];
  if (pcb->used && !pcb->closed && pcb->state >= 3 && pcb->state <= 6) {
    rip = pcb->remote_ip;
    need_arp = how != 0;
  }
  spin_unlock_irqrestore(&tcp_lock, flags);
  if (need_arp && rip)
    tcp_prepare_arp(rip);
  spin_lock_irqsave(&tcp_lock, &flags);
  pcb = &tcps[pcb_idx];
  if (!pcb->used || pcb->closed ||
      (pcb->state != 3 && pcb->state != 4 &&
       pcb->state != 5 && pcb->state != 6)) {
    spin_unlock_irqrestore(&tcp_lock, flags);
    return -ENOTCONN;
  }
  if (how == 0) {
    spin_unlock_irqrestore(&tcp_lock, flags);
    return 0;
  }
  if (pcb->state == 5 || pcb->state == 6 || pcb->fin_pending) {
    spin_unlock_irqrestore(&tcp_lock, flags);
    return 0;
  }
  pcb->fin_pending = 1;
  tcp_flush_locked(pcb, clock_monotonic_ns());
  spin_unlock_irqrestore(&tcp_lock, flags);
  return 0;
}

void tcp_close(int pcb_idx) {
  if (pcb_idx < 0 || pcb_idx >= MAX_TCP)
    return;
  uint64_t flags;
  uint32_t rip = 0;
  int prepare = 0;
  spin_lock_irqsave(&tcp_lock, &flags);
  struct tcp_pcb *pcb = &tcps[pcb_idx];
  if (pcb->used && !pcb->closed && pcb->state >= 3 && pcb->state <= 6) {
    rip = pcb->remote_ip;
    prepare = 1;
  }
  spin_unlock_irqrestore(&tcp_lock, flags);
  if (prepare && rip)
    tcp_prepare_arp(rip);
  spin_lock_irqsave(&tcp_lock, &flags);
  pcb = &tcps[pcb_idx];
  if (!pcb->used || pcb->closed) {
    spin_unlock_irqrestore(&tcp_lock, flags);
    return;
  }
  if (pcb->state == 1) {
    for (int i = 0; i < MAX_TCP; i++) {
      if (i != pcb_idx && tcps[i].used &&
          tcps[i].listen_pcb == pcb_idx)
        tcp_free_pcb_locked(&tcps[i]);
    }
    tcp_free_pcb_locked(pcb);
  } else if (pcb->state >= 3 && pcb->state <= 6) {
    if ((pcb->state == 3 || pcb->state == 4) && !pcb->fin_sent)
      pcb->fin_pending = 1;
    uint64_t now = clock_monotonic_ns();
    tcp_flush_locked(pcb, now);
    pcb->closed = 1;
    pcb->close_deadline_ns = now + TCP_CLOSE_LINGER_NS;
    if (tcp_closed_complete_locked(pcb, now))
      tcp_free_pcb_locked(pcb);
  } else {
    tcp_free_pcb_locked(pcb);
  }
  spin_unlock_irqrestore(&tcp_lock, flags);
}

#endif
