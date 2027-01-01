#include <autoconf.h>
#include <kernel/console.h>
#include <kernel/kmalloc.h>
#include <kernel/string.h>
#include <kernel/types.h>
#include <kernel/spinlock.h>
#include <kernel/time.h>

#ifdef CONFIG_NET
extern void put_u64(uint64_t v);
uint32_t my_ip = 0;
uint32_t my_mask = 0;
uint32_t my_gw = 0;
uint8_t my_mac[6];
void net_poll_rx(void);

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
DEFINE_SPINLOCK(udp_lock);
static struct udp_packet *udp_queue_head = NULL;
static struct udp_packet *udp_queue_tail = NULL;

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
DEFINE_SPINLOCK(icmp_lock);
static struct icmp_packet *icmp_queue_head = NULL;
static struct icmp_packet *icmp_queue_tail = NULL;

int net_send_icmp(uint32_t dst_ip, uint8_t *data, int len);

uint16_t ip_checksum(void *data, int len) {
  uint32_t sum = 0;
  uint8_t *bytes = (uint8_t *)data;
  for (int i = 0; i < len - 1; i += 2) {
    sum += (bytes[i] << 8) | bytes[i + 1];
  }
  if (len & 1) {
    sum += bytes[len - 1] << 8;
  }
  while (sum >> 16)
    sum = (sum & 0xFFFF) + (sum >> 16);
  return ~sum;
}

void netif_tx(uint8_t *pkt, int len) {
#ifdef CONFIG_NET_E1000
  extern int e1000_is_active(void);
  extern void e1000_tx(uint8_t *pkt, int len);
  if (e1000_is_active()) {
    e1000_tx(pkt, len);
    return;
  }
#endif
#ifdef CONFIG_NET_RTL8139
  extern void rtl8139_tx(uint8_t *pkt, int len);
  rtl8139_tx(pkt, len);
#endif
}

static void send_arp_reply(uint32_t target_ip, uint8_t *target_mac) {
  uint8_t pkt[42];
  memset(pkt, 0, 42);
  memcpy(pkt, target_mac, 6);
  memcpy(pkt + 6, my_mac, 6);
  pkt[12] = 0x08;
  pkt[13] = 0x06;
  pkt[14] = 0;
  pkt[15] = 1;
  pkt[16] = 0x08;
  pkt[17] = 0;
  pkt[18] = 6;
  pkt[19] = 4;
  pkt[20] = 0;
  pkt[21] = 2;
  memcpy(pkt + 22, my_mac, 6);
  *(uint32_t *)(pkt + 28) = my_ip;
  memcpy(pkt + 32, target_mac, 6);
  *(uint32_t *)(pkt + 38) = target_ip;
  netif_tx(pkt, 42);
}

static uint8_t arp_cache_mac[6] = {0};
static uint32_t arp_cache_ip = 0;
static spinlock_t arp_lock = SPINLOCK_INIT;

static void arp_request(uint32_t target_ip) {
  uint8_t pkt[42];
  memset(pkt, 0, 42);
  uint8_t bcast[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
  memcpy(pkt, bcast, 6);
  memcpy(pkt + 6, my_mac, 6);
  pkt[12] = 0x08;
  pkt[13] = 0x06;
  pkt[14] = 0;
  pkt[15] = 1;
  pkt[16] = 0x08;
  pkt[17] = 0;
  pkt[18] = 6;
  pkt[19] = 4;
  pkt[20] = 0;
  pkt[21] = 1;
  memcpy(pkt + 22, my_mac, 6);
  *(uint32_t *)(pkt + 28) = my_ip;
  memcpy(pkt + 32, bcast, 6);
  *(uint32_t *)(pkt + 38) = target_ip;
  netif_tx(pkt, 42);
}

static int arp_lookup(uint32_t ip, uint8_t *out_mac) {
  uint64_t flags;
  spin_lock_irqsave(&arp_lock, &flags);
  if (arp_cache_ip != ip) {
    spin_unlock_irqrestore(&arp_lock, flags);
    return -1;
  }
  memcpy(out_mac, arp_cache_mac, 6);
  spin_unlock_irqrestore(&arp_lock, flags);
  return 0;
}

static void arp_learn(uint32_t ip, const uint8_t *mac) {
  if (!ip)
    return;
  uint64_t flags;
  spin_lock_irqsave(&arp_lock, &flags);
  arp_cache_ip = ip;
  memcpy(arp_cache_mac, mac, 6);
  spin_unlock_irqrestore(&arp_lock, flags);
}

int arp_resolve_nonblock(uint32_t ip, uint8_t *out_mac) {
  if (arp_lookup(ip, out_mac) == 0)
    return 0;
  arp_request(ip);
  return -1;
}

int arp_resolve(uint32_t ip, uint8_t *out_mac) {
  if (arp_lookup(ip, out_mac) == 0)
    return 0;

  for (int attempt = 0; attempt < 3; attempt++) {
    arp_request(ip);
    for (int wait = 0; wait < 10000; wait++) {
      net_poll_rx();
      if (arp_lookup(ip, out_mac) == 0)
        return 0;
    }
  }
  return -1;
}

void netif_rx_packet(uint8_t *pkt, int len) {
  if (len < 14)
    return;
  uint16_t ethertype = (pkt[12] << 8) | pkt[13];

  if (ethertype == 0x0806) {
    if (len >= 42) {
      uint8_t op = pkt[21];
      if (op == 2) {
        uint32_t sender_ip = *(uint32_t *)(pkt + 28);
        arp_learn(sender_ip, pkt + 22);
      }
      if (op == 1) {
        uint32_t target_ip = *(uint32_t *)(pkt + 38);
        if (target_ip == my_ip) {
          send_arp_reply(*(uint32_t *)(pkt + 28), pkt + 22);
        }
      }
    }
  } else if (ethertype == 0x0800) {
    if (len < 34)
      return;

    uint8_t ihl = (pkt[14] & 0x0F) * 4;
    if (ihl < 20 || 14 + ihl > len)
      return;

    uint16_t ip_total_len = (pkt[16] << 8) | pkt[17];
    if (ip_total_len < ihl || 14 + ip_total_len > len)
      return;

    uint8_t proto = pkt[23];
    uint32_t dst_ip = *(uint32_t *)(pkt + 30);
    if (dst_ip != my_ip)
      return;

    uint32_t pkt_src_ip = *(uint32_t *)(pkt + 26);
    uint32_t pkt_next_hop = ((pkt_src_ip & my_mask) == (my_ip & my_mask))
                                ? pkt_src_ip
                                : my_gw;
    arp_learn(pkt_next_hop, pkt + 6);

    if (proto == 17) {
      if (ip_total_len < ihl + 8)
        return;

      uint8_t *udp = pkt + 14 + ihl;
      uint16_t src_port = (udp[0] << 8) | udp[1];
      uint16_t dst_port = (udp[2] << 8) | udp[3];
      uint16_t udp_len = (udp[4] << 8) | udp[5];

      if (udp_len < 8 || udp_len > 1508 ||
          udp_len > ip_total_len - ihl) {
        return;
      }

      uint8_t *payload = udp + 8;
      int payload_len = udp_len - 8;

#define MAX_UDP_PACKETS 8
      static struct udp_packet udp_pool[MAX_UDP_PACKETS];
      static int udp_pool_idx = 0;

      uint64_t uflags;
      spin_lock_irqsave(&udp_lock, &uflags);
      struct udp_packet *p = NULL;
      for (int i = 0; i < MAX_UDP_PACKETS; i++) {
        int idx = (udp_pool_idx + i) % MAX_UDP_PACKETS;
        if (!udp_pool[idx].in_use) {
          p = &udp_pool[idx];
          udp_pool_idx = (idx + 1) % MAX_UDP_PACKETS;
          break;
        }
      }
      if (!p) {
        spin_unlock_irqrestore(&udp_lock, uflags);
        return;
      }
      p->in_use = 1;
      p->src_ip = *(uint32_t *)(pkt + 26);
      p->src_port = src_port;
      p->dst_port = dst_port;
      p->len = payload_len;
      p->rx_time_ns = clock_realtime_ns();
      memcpy(p->data, payload, payload_len);
      p->next = NULL;

      if (!udp_queue_head)
        udp_queue_head = p;
      else
        udp_queue_tail->next = p;
      udp_queue_tail = p;
      spin_unlock_irqrestore(&udp_lock, uflags);

    } else if (proto == 6) {
      if (ip_total_len < ihl + 20 || ip_total_len > 4096) {
        return;
      }

      uint8_t *tcp = pkt + 14 + ihl;
      int tcp_len = ip_total_len - ihl;
      uint32_t src_ip = pkt_src_ip;

      extern void tcp_input(uint8_t *tcp, int len, uint32_t src_ip,
                            uint32_t dst_ip);
      tcp_input(tcp, tcp_len, src_ip, dst_ip);
    } else if (proto == 1) {
      if (ip_total_len < ihl + 8)
        return;

      uint8_t *icmp = pkt + 14 + ihl;
      int icmp_len = ip_total_len - ihl;
      if (icmp_len > 1500)
        return;
      if (icmp[0] == 8 && icmp[1] == 0) {
        uint8_t reply[1500];
        memcpy(reply, icmp, icmp_len);
        reply[0] = 0;
        reply[1] = 0;
        net_send_icmp(pkt_src_ip, reply, icmp_len);
      } else if (icmp[0] == 0 && icmp[1] == 0) {
        uint16_t id = (icmp[4] << 8) | icmp[5];
#define MAX_ICMP_PACKETS 8
        static struct icmp_packet icmp_pool[MAX_ICMP_PACKETS];
        static int icmp_pool_idx = 0;

        uint64_t iflags;
        spin_lock_irqsave(&icmp_lock, &iflags);
        struct icmp_packet *p = NULL;
        for (int i = 0; i < MAX_ICMP_PACKETS; i++) {
          int idx = (icmp_pool_idx + i) % MAX_ICMP_PACKETS;
          if (!icmp_pool[idx].in_use) {
            p = &icmp_pool[idx];
            icmp_pool_idx = (idx + 1) % MAX_ICMP_PACKETS;
            break;
          }
        }
        if (p) {
          p->in_use = 1;
          p->src_ip = pkt_src_ip;
          p->id = id;
          p->ttl = pkt[22];
          p->len = icmp_len;
          p->rx_time_ns = clock_realtime_ns();
          memcpy(p->data, icmp, icmp_len);
          p->next = NULL;
          if (!icmp_queue_head)
            icmp_queue_head = p;
          else
            icmp_queue_tail->next = p;
          icmp_queue_tail = p;
        }
        spin_unlock_irqrestore(&icmp_lock, iflags);
      }
    }
  }
}

int net_send_udp(uint32_t dst_ip, uint16_t src_port, uint16_t dst_port,
                 uint8_t *data, int len) {
  uint8_t pkt[1500];
  int total_len = 14 + 20 + 8 + len;
  if (total_len > 1500)
    return -1;

  uint8_t dst_mac[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
  extern int arp_resolve(uint32_t ip, uint8_t *out_mac);
  uint32_t next_hop = dst_ip;
  if ((dst_ip & my_mask) != (my_ip & my_mask))
    next_hop = my_gw;
  if (dst_ip != 0xFFFFFFFF && next_hop != 0)
    arp_resolve(next_hop, dst_mac);
  memcpy(pkt, dst_mac, 6);
  memcpy(pkt + 6, my_mac, 6);
  pkt[12] = 0x08;
  pkt[13] = 0x00;
  pkt[14] = 0x45;
  pkt[15] = 0x00;

  uint16_t ip_len = 20 + 8 + len;
  pkt[16] = ip_len >> 8;
  pkt[17] = ip_len & 0xFF;
  pkt[18] = 0;
  pkt[19] = 1;
  pkt[20] = 0x40;
  pkt[21] = 0x00;
  pkt[22] = 64;
  pkt[23] = 17;
  pkt[24] = 0;
  pkt[25] = 0;

  *(uint32_t *)(pkt + 26) = my_ip;
  *(uint32_t *)(pkt + 30) = dst_ip;

  uint16_t csum = ip_checksum(pkt + 14, 20);
  pkt[24] = csum >> 8;
  pkt[25] = csum & 0xFF;

  uint8_t *udp = pkt + 34;
  udp[0] = src_port >> 8;
  udp[1] = src_port & 0xFF;
  udp[2] = dst_port >> 8;
  udp[3] = dst_port & 0xFF;

  uint16_t udp_len = 8 + len;
  udp[4] = udp_len >> 8;
  udp[5] = udp_len & 0xFF;
  udp[6] = 0;
  udp[7] = 0;
  memcpy(udp + 8, data, len);

  netif_tx(pkt, total_len);
  return len;
}

int net_send_icmp(uint32_t dst_ip, uint8_t *data, int len) {
  uint8_t pkt[1500];
  if (len < 8 || len > 1466)
    return -1;

  int total_len = 14 + 20 + len;
  uint8_t dst_mac[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
  extern int arp_resolve(uint32_t ip, uint8_t *out_mac);
  uint32_t next_hop = dst_ip;
  if ((dst_ip & my_mask) != (my_ip & my_mask))
    next_hop = my_gw;
  if (dst_ip != 0xFFFFFFFF && next_hop != 0)
    arp_resolve(next_hop, dst_mac);
  memcpy(pkt, dst_mac, 6);
  memcpy(pkt + 6, my_mac, 6);
  pkt[12] = 0x08;
  pkt[13] = 0x00;
  pkt[14] = 0x45;
  pkt[15] = 0x00;

  uint16_t ip_len = 20 + len;
  pkt[16] = ip_len >> 8;
  pkt[17] = ip_len & 0xFF;
  pkt[18] = 0;
  pkt[19] = 1;
  pkt[20] = 0x40;
  pkt[21] = 0x00;
  pkt[22] = 64;
  pkt[23] = 1;
  pkt[24] = 0;
  pkt[25] = 0;

  *(uint32_t *)(pkt + 26) = my_ip;
  *(uint32_t *)(pkt + 30) = dst_ip;

  uint16_t csum = ip_checksum(pkt + 14, 20);
  pkt[24] = csum >> 8;
  pkt[25] = csum & 0xFF;

  uint8_t *icmp = pkt + 34;
  memcpy(icmp, data, len);
  icmp[2] = 0;
  icmp[3] = 0;
  csum = ip_checksum(icmp, len);
  icmp[2] = csum >> 8;
  icmp[3] = csum & 0xFF;

  netif_tx(pkt, total_len);
  return len;
}

static int udp_packet_matches(struct udp_packet *p, uint16_t port,
                              uint32_t peer_ip, uint16_t peer_port,
                              int connected) {
  if (p->dst_port != port)
    return 0;
  if (connected && (p->src_ip != peer_ip || p->src_port != peer_port))
    return 0;
  return 1;
}

struct udp_packet *net_recv_udp_peer(uint16_t port, uint32_t peer_ip,
                                     uint16_t peer_port, int connected) {
  struct udp_packet *prev = NULL;
  uint64_t flags;
  spin_lock_irqsave(&udp_lock, &flags);
  struct udp_packet *curr = udp_queue_head;

  while (curr) {
    if (udp_packet_matches(curr, port, peer_ip, peer_port, connected)) {
      if (prev) {
        prev->next = curr->next;
      } else {
        udp_queue_head = curr->next;
      }
      if (!curr->next) {
        udp_queue_tail = prev;
      }
      break;
    }
    prev = curr;
    curr = curr->next;
  }
  spin_unlock_irqrestore(&udp_lock, flags);
  return curr;
}

struct udp_packet *net_recv_udp(uint16_t port) {
  return net_recv_udp_peer(port, 0, 0, 0);
}

int net_udp_pending_peer(uint16_t port, uint32_t peer_ip,
                         uint16_t peer_port, int connected) {
  uint64_t flags;
  int found = 0;
  spin_lock_irqsave(&udp_lock, &flags);
  for (struct udp_packet *p = udp_queue_head; p; p = p->next) {
    if (udp_packet_matches(p, port, peer_ip, peer_port, connected)) {
      found = 1;
      break;
    }
  }
  spin_unlock_irqrestore(&udp_lock, flags);
  return found;
}

int net_udp_pending(uint16_t port) {
  return net_udp_pending_peer(port, 0, 0, 0);
}

void net_free_udp(struct udp_packet *p) {
  if (!p)
    return;
  uint64_t flags;
  spin_lock_irqsave(&udp_lock, &flags);
  p->in_use = 0;
  p->next = NULL;
  spin_unlock_irqrestore(&udp_lock, flags);
}

static int icmp_packet_matches(struct icmp_packet *p, uint16_t id,
                               uint32_t peer_ip, int connected) {
  if (p->id != id)
    return 0;
  if (connected && p->src_ip != peer_ip)
    return 0;
  return 1;
}

struct icmp_packet *net_recv_icmp_peer(uint16_t id, uint32_t peer_ip,
                                       int connected) {
  struct icmp_packet *prev = NULL;
  uint64_t flags;
  spin_lock_irqsave(&icmp_lock, &flags);
  struct icmp_packet *curr = icmp_queue_head;

  while (curr) {
    if (icmp_packet_matches(curr, id, peer_ip, connected)) {
      if (prev) {
        prev->next = curr->next;
      } else {
        icmp_queue_head = curr->next;
      }
      if (!curr->next) {
        icmp_queue_tail = prev;
      }
      break;
    }
    prev = curr;
    curr = curr->next;
  }
  spin_unlock_irqrestore(&icmp_lock, flags);
  return curr;
}

struct icmp_packet *net_recv_icmp(uint16_t id) {
  return net_recv_icmp_peer(id, 0, 0);
}

int net_icmp_pending_peer(uint16_t id, uint32_t peer_ip, int connected) {
  uint64_t flags;
  int found = 0;
  spin_lock_irqsave(&icmp_lock, &flags);
  for (struct icmp_packet *p = icmp_queue_head; p; p = p->next) {
    if (icmp_packet_matches(p, id, peer_ip, connected)) {
      found = 1;
      break;
    }
  }
  spin_unlock_irqrestore(&icmp_lock, flags);
  return found;
}

int net_icmp_pending(uint16_t id) {
  return net_icmp_pending_peer(id, 0, 0);
}

void net_free_icmp(struct icmp_packet *p) {
  if (!p)
    return;
  uint64_t flags;
  spin_lock_irqsave(&icmp_lock, &flags);
  p->in_use = 0;
  p->next = NULL;
  spin_unlock_irqrestore(&icmp_lock, flags);
}

static uint32_t net_parse_u32(const char *s) {
  if (!s)
    return 0;
  uint32_t base = 10;
  if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
    base = 16;
    s += 2;
  }
  uint32_t v = 0;
  for (; *s; s++) {
    uint32_t d;
    if (*s >= '0' && *s <= '9')
      d = (uint32_t)(*s - '0');
    else if (base == 16 && *s >= 'a' && *s <= 'f')
      d = (uint32_t)(*s - 'a' + 10);
    else if (base == 16 && *s >= 'A' && *s <= 'F')
      d = (uint32_t)(*s - 'A' + 10);
    else
      break;
    v = v * base + d;
  }
  return v;
}

static uint32_t net_parse_ipv4(const char *s) {
  if (!s)
    return 0;
  uint32_t v = 0;
  const char *p = s;
  int dots = 0;
  for (const char *q = s; *q; q++)
    if (*q == '.')
      dots++;
  if (dots == 3) {
    uint32_t parts[4] = {0, 0, 0, 0};
    for (int i = 0; i < 4; i++) {
      uint32_t part = 0;
      while (*p >= '0' && *p <= '9') {
        part = part * 10 + (uint32_t)(*p - '0');
        p++;
      }
      parts[i] = part;
      if (i < 3) {
        if (*p != '.')
          return 0;
        p++;
      }
    }
    return parts[0] | (parts[1] << 8) | (parts[2] << 16) | (parts[3] << 24);
  }
  v = net_parse_u32(s);
  return ((v & 0x000000FFU) << 24) | ((v & 0x0000FF00U) << 8) |
         ((v & 0x00FF0000U) >> 8) | ((v & 0xFF000000U) >> 24);
}

void net_init() {
#ifdef CONFIG_NET_E1000
  extern int e1000_is_active(void);
  if (e1000_is_active()) {
    extern uint8_t e1000_mac[6];
    memcpy(my_mac, e1000_mac, 6);
  } else
#endif
  {
    extern uint8_t mac_addr[6];
    memcpy(my_mac, mac_addr, 6);
  }

#ifdef CONFIG_NET_IP_ADDR
  my_ip = net_parse_ipv4(CONFIG_NET_IP_ADDR);
#endif
#ifdef CONFIG_NET_SUBNET_MASK
  my_mask = net_parse_ipv4(CONFIG_NET_SUBNET_MASK);
#endif
#ifdef CONFIG_NET_GATEWAY
  my_gw = net_parse_ipv4(CONFIG_NET_GATEWAY);
#endif
  if (!my_mask)
    my_mask = 0x00FFFFFF;

  con_puts("[NET] Stack initialized. IP: ");
  put_u64(my_ip & 0xFF);
  con_puts(".");
  put_u64((my_ip >> 8) & 0xFF);
  con_puts(".");
  put_u64((my_ip >> 16) & 0xFF);
  con_puts(".");
  put_u64((my_ip >> 24) & 0xFF);
  con_puts("\n");
}

void net_set_ip(uint32_t ip) { my_ip = ip; }
void net_set_mask(uint32_t mask) { my_mask = mask; }
void net_set_gw(uint32_t gw) { my_gw = gw; }

void net_poll_rx(void) {
#ifdef CONFIG_NET_E1000
  extern int e1000_is_active(void);
  extern void e1000_poll_rx(void);
  if (e1000_is_active())
    e1000_poll_rx();
#endif

#ifdef CONFIG_NET_RTL8139
  extern int rtl8139_is_active(void);
  extern void rtl8139_poll_rx(void);
  if (rtl8139_is_active())
    rtl8139_poll_rx();
#endif
  extern void tcp_timer_poll(void);
  tcp_timer_poll();
}

#endif
