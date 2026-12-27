#include <autoconf.h>
#ifdef CONFIG_KMALLOC
#include <kernel/kmalloc.h>
#include <kernel/pmm.h>
#include <kernel/percpu.h>
#include <kernel/string.h>
#include <kernel/spinlock.h>
extern void con_puts(const char *s);
extern void put_u64(uint64_t v);
#ifdef CONFIG_VM
#define HEAP_SIZE (1024 * 1024)
#else
#define HEAP_SIZE (8 * 1024 * 1024)
#endif
static uint8_t heap[HEAP_SIZE];
DEFINE_SPINLOCK(kmalloc_lock);
struct hdr {
  uint32_t size;
  uint32_t free;
  struct hdr *next;
};
static struct hdr *fl;
#ifdef CONFIG_VM
#define PAGE_META_PAGES (PHYS_MAP_SIZE >> 12)
#define SLAB_CLASSES 9
#define CPU_CACHE_MAX 32
#define CPU_CACHE_BATCH 16
#define LARGE_HDR_SIZE 64
#define LARGE_MAGIC 0x4b4d4c47ULL
static const uint16_t slab_sizes[SLAB_CLASSES] = {
  8, 16, 32, 64, 128, 256, 512, 1024, 2048
};
static const uint8_t slab_orders[SLAB_CLASSES] = {
  0, 0, 0, 0, 0, 0, 0, 1, 1
};
struct slab_page {
  void *freelist;
  struct slab_page *next;
  struct slab_page *prev;
  uint32_t inuse;
  uint8_t on_list;
};
struct km_class {
  spinlock_t lock;
  struct slab_page *partial;
} __attribute__((aligned(64)));
struct cpu_cache {
  void *objs[SLAB_CLASSES][CPU_CACHE_MAX];
  uint16_t count[SLAB_CLASSES];
} __attribute__((aligned(64)));
struct large_hdr {
  uint64_t magic;
  uint64_t pages;
};
static struct km_class classes[SLAB_CLASSES];
static struct cpu_cache cpu_caches[MAX_CPUS];
static uint8_t page_meta[PAGE_META_PAGES];
static int page_alloc_ready;
#endif
static void *kmalloc_oom(size_t n) {
  con_puts("[KMALLOC] OUT OF MEMORY! Requested: ");
  put_u64(n);
  con_puts(" bytes\n");
  return 0;
}
static void *boot_alloc(size_t n) {
  n = (n + 7) & ~7UL;
  uint64_t flags;
  void *ptr = 0;
  spin_lock_irqsave(&kmalloc_lock, &flags);
  for (struct hdr *h = fl; h; h = h->next) {
    if (h->free && h->size >= n) {
      if (h->size >= n + sizeof(struct hdr) + 8) {
        struct hdr *nh = (struct hdr *)((uint8_t *)(h + 1) + n);
        nh->size = h->size - n - sizeof(struct hdr);
        nh->free = 1;
        nh->next = h->next;
        h->size = n;
        h->next = nh;
      }
      h->free = 0;
      ptr = (void *)(h + 1);
      break;
    }
  }
  spin_unlock_irqrestore(&kmalloc_lock, flags);
  if (!ptr)
    return kmalloc_oom(n);
  memset(ptr, 0, n);
  return ptr;
}
static void boot_free(void *p) {
  uint64_t flags;
  spin_lock_irqsave(&kmalloc_lock, &flags);
  struct hdr *h = ((struct hdr *)p) - 1;
  h->free = 1;
  for (struct hdr *c = fl; c; c = c->next) {
    while (c->free && c->next && c->next->free &&
           (uint8_t *)(c + 1) + c->size == (uint8_t *)c->next) {
      c->size += sizeof(struct hdr) + c->next->size;
      c->next = c->next->next;
    }
  }
  spin_unlock_irqrestore(&kmalloc_lock, flags);
}
#ifdef CONFIG_VM
static size_t slab_obj_offset(void) {
  return (sizeof(struct slab_page) + 15) & ~15UL;
}
static void slab_list_add(struct km_class *c, struct slab_page *s) {
  s->prev = 0;
  s->next = c->partial;
  if (c->partial)
    c->partial->prev = s;
  c->partial = s;
  s->on_list = 1;
}
static void slab_list_remove(struct km_class *c, struct slab_page *s) {
  if (s->prev)
    s->prev->next = s->next;
  else
    c->partial = s->next;
  if (s->next)
    s->next->prev = s->prev;
  s->next = 0;
  s->prev = 0;
  s->on_list = 0;
}
static struct slab_page *slab_new_locked(int ci) {
  unsigned int order = slab_orders[ci];
  uint64_t pa = pmm_alloc_order(order);
  if (!pa)
    return 0;
  size_t pages = 1UL << order;
  size_t pfn = (size_t)(pa >> 12);
  struct slab_page *s = (struct slab_page *)phys_to_virt(pa);
  memset(s, 0, sizeof(*s));
  size_t off = slab_obj_offset();
  size_t sz = slab_sizes[ci];
  size_t total = (pages * 4096 - off) / sz;
  if (!total) {
    pmm_free_order(pa, order);
    return 0;
  }
  uint8_t *start = (uint8_t *)s + off;
  for (size_t i = total; i > 0; i--) {
    void *obj = (void *)(start + (i - 1) * sz);
    *(void **)obj = s->freelist;
    s->freelist = obj;
  }
  for (size_t k = 0; k < pages; k++)
    page_meta[pfn + k] = (uint8_t)(ci + 1);
  return s;
}
static void *slab_take_locked(int ci) {
  struct km_class *c = &classes[ci];
  if (!c->partial) {
    struct slab_page *ns = slab_new_locked(ci);
    if (!ns)
      return 0;
    slab_list_add(c, ns);
  }
  struct slab_page *s = c->partial;
  void *obj = s->freelist;
  s->freelist = *(void **)obj;
  s->inuse++;
  if (!s->freelist)
    slab_list_remove(c, s);
  return obj;
}
static void slab_put_locked(int ci, void *obj) {
  unsigned int order = slab_orders[ci];
  uint64_t phys = virt_to_phys((uint64_t)obj);
  size_t pfn = (size_t)(phys >> 12);
  size_t pages = 1UL << order;
  size_t base_pfn = pfn & ~(pages - 1);
  struct slab_page *s = (struct slab_page *)phys_to_virt((uint64_t)base_pfn << 12);
  struct km_class *c = &classes[ci];
  *(void **)obj = s->freelist;
  s->freelist = obj;
  if (s->inuse)
    s->inuse--;
  if (!s->inuse) {
    if (s->on_list)
      slab_list_remove(c, s);
    for (size_t k = 0; k < pages; k++)
      page_meta[base_pfn + k] = 0;
    pmm_free_order((uint64_t)base_pfn << 12, order);
    return;
  }
  if (!s->on_list)
    slab_list_add(c, s);
}
static int slab_refill(int ci, void **out, size_t want) {
  struct km_class *c = &classes[ci];
  spin_lock(&c->lock);
  size_t got = 0;
  while (got < want) {
    void *obj = slab_take_locked(ci);
    if (!obj)
      break;
    out[got++] = obj;
  }
  spin_unlock(&c->lock);
  return (int)got;
}
static void *slab_alloc_global(int ci) {
  uint64_t flags;
  spin_lock_irqsave(&classes[ci].lock, &flags);
  void *obj = slab_take_locked(ci);
  spin_unlock_irqrestore(&classes[ci].lock, flags);
  return obj;
}
static void slab_free_global(int ci, void *obj) {
  uint64_t flags;
  spin_lock_irqsave(&classes[ci].lock, &flags);
  slab_put_locked(ci, obj);
  spin_unlock_irqrestore(&classes[ci].lock, flags);
}
static void *large_alloc(size_t n) {
  if (n > PHYS_MAP_SIZE - LARGE_HDR_SIZE)
    return 0;
  size_t pages = (n + 4095) / 4096;
  if (pages <= (1UL << PMM_MAX_ORDER)) {
    unsigned int order = 0;
    while ((1UL << order) < pages)
      order++;
    uint64_t pa = pmm_alloc_order(order);
    if (!pa)
      return 0;
    size_t pfn = (size_t)(pa >> 12);
    page_meta[pfn] = (uint8_t)(0x80U | order);
    return phys_to_virt(pa);
  }
  size_t total = n + LARGE_HDR_SIZE;
  pages = (total + 4095) / 4096;
  uint64_t pa = pmm_alloc_contig_top(pages, 0x100000ULL, PHYS_MAP_SIZE);
  if (!pa)
    return 0;
  size_t pfn = (size_t)(pa >> 12);
  struct large_hdr *lh = (struct large_hdr *)phys_to_virt(pa);
  lh->magic = LARGE_MAGIC;
  lh->pages = pages;
  page_meta[pfn] = 0xFF;
  return (uint8_t *)lh + LARGE_HDR_SIZE;
}
static void large_free(size_t pfn, uint8_t meta) {
  if (meta == 0xFF) {
    struct large_hdr *lh = (struct large_hdr *)phys_to_virt((uint64_t)pfn << 12);
    if (lh->magic != LARGE_MAGIC)
      return;
    size_t pages = (size_t)lh->pages;
    if (!pages || pages > PAGE_META_PAGES || pfn + pages > PAGE_META_PAGES)
      return;
    page_meta[pfn] = 0;
    for (size_t i = 0; i < pages; i++)
      pmm_free(((uint64_t)pfn + i) << 12);
    return;
  }
  unsigned int order = (unsigned int)(meta & 0x7F);
  if (order > PMM_MAX_ORDER)
    return;
  size_t pages = 1UL << order;
  size_t base_pfn = pfn & ~(pages - 1);
  if (base_pfn != pfn)
    return;
  page_meta[pfn] = 0;
  pmm_free_order((uint64_t)pfn << 12, order);
}
static void page_free_kmalloc(void *p) {
  uint64_t phys = virt_to_phys((uint64_t)p);
  size_t pfn = (size_t)(phys >> 12);
  if (pfn >= PAGE_META_PAGES)
    return;
  uint8_t meta = page_meta[pfn];
  if (!meta)
    return;
  if (meta & 0x80) {
    large_free(pfn, meta);
    return;
  }
  int ci = (int)meta - 1;
  if (ci < 0 || ci >= SLAB_CLASSES)
    return;
  uint32_t cpu = percpu_cpu_id();
  if (cpu >= MAX_CPUS) {
    slab_free_global(ci, p);
    return;
  }
  uint64_t flags = irq_save();
  struct cpu_cache *cc = &cpu_caches[cpu];
  if (cc->count[ci] >= CPU_CACHE_MAX) {
    void *spill[CPU_CACHE_MAX / 2];
    size_t nspill = CPU_CACHE_MAX / 2;
    for (size_t i = 0; i < nspill; i++)
      spill[i] = cc->objs[ci][--cc->count[ci]];
    struct km_class *c = &classes[ci];
    spin_lock(&c->lock);
    for (size_t i = 0; i < nspill; i++)
      slab_put_locked(ci, spill[i]);
    spin_unlock(&c->lock);
  }
  cc->objs[ci][cc->count[ci]++] = p;
  irq_restore(flags);
}
static void *page_alloc_kmalloc(size_t n) {
  size_t req = (n + 7) & ~7UL;
  if (req > slab_sizes[SLAB_CLASSES - 1]) {
    void *p = large_alloc(req);
    if (!p)
      return 0;
    memset(p, 0, req);
    return p;
  }
  int ci = 0;
  while ((size_t)slab_sizes[ci] < req)
    ci++;
  uint32_t cpu = percpu_cpu_id();
  void *p = 0;
  if (cpu >= MAX_CPUS) {
    p = slab_alloc_global(ci);
  } else {
    uint64_t flags = irq_save();
    struct cpu_cache *cc = &cpu_caches[cpu];
    if (cc->count[ci]) {
      p = cc->objs[ci][--cc->count[ci]];
    } else {
      void *batch[CPU_CACHE_BATCH];
      int got = slab_refill(ci, batch, CPU_CACHE_BATCH);
      if (got > 0) {
        p = batch[--got];
        while (got > 0)
          cc->objs[ci][cc->count[ci]++] = batch[--got];
      }
    }
    irq_restore(flags);
  }
  if (!p)
    return 0;
  memset(p, 0, req);
  return p;
}
#endif
void kmalloc_init(void) {
  fl = (struct hdr *)heap;
  fl->size = HEAP_SIZE - sizeof(struct hdr);
  fl->free = 1;
  fl->next = 0;
  spinlock_init(&kmalloc_lock);
#ifdef CONFIG_VM
  for (int i = 0; i < SLAB_CLASSES; i++)
    spinlock_init(&classes[i].lock);
#endif
}
void *kmalloc(size_t n) {
#ifdef CONFIG_VM
  if (page_alloc_ready) {
    if (n > PHYS_MAP_SIZE)
      return kmalloc_oom(n);
    void *p = page_alloc_kmalloc(n);
    return p ? p : kmalloc_oom(n);
  }
#endif
  return boot_alloc(n);
}
void kfree(void *p) {
  if (!p)
    return;
  uintptr_t u = (uintptr_t)p;
  if (u >= (uintptr_t)heap && u < (uintptr_t)heap + HEAP_SIZE) {
#ifdef CONFIG_VM
    if (page_alloc_ready)
      return;
#endif
    boot_free(p);
    return;
  }
#ifdef CONFIG_VM
  if (page_alloc_ready)
    page_free_kmalloc(p);
#endif
}
#ifdef CONFIG_VM
void kmalloc_relocate(void) {
  page_alloc_ready = 1;
  con_puts("[OK] kmalloc: heap moved above user address range.\n");
}
#endif
#endif
