#include <autoconf.h>
#ifdef CONFIG_VM
#include <kernel/console.h>
#include <kernel/pmm.h>
#include <kernel/string.h>
#include <kernel/vm.h>
#include <kernel/smp.h>
#define PTE_P 0x1
#define MASK 0x000FFFFFFFFFF000ULL
#define PTE_COW 0x200ULL
#define PHYS_MAP_IDX 256
#define KSHARED_IDX 510

extern void hex64(uint64_t v);
extern void put_u64(uint64_t v);

uint64_t boot_cr3 = 0;
spinlock_t vm_lock __attribute__((aligned(64))) = SPINLOCK_INIT;
#define PT_LOCK_BUCKETS 64
static spinlock_t pt_locks[PT_LOCK_BUCKETS] __attribute__((aligned(64)));

static inline uint32_t pt_bucket(uint64_t cr3) {
  uint64_t h = (cr3 >> 12) * 0x9E3779B97F4A7C15ULL;
  return (uint32_t)(h >> 32) & (PT_LOCK_BUCKETS - 1);
}

static inline uint64_t pt_lock_irqsave(uint64_t cr3) {
  uint64_t flags;
  spin_lock_irqsave(&pt_locks[pt_bucket(cr3)], &flags);
  return flags;
}

static inline void pt_unlock_irqrestore(uint64_t cr3, uint64_t flags) {
  spin_unlock_irqrestore(&pt_locks[pt_bucket(cr3)], flags);
}

void vm_init(void) {
  __asm__ volatile("mov %%cr3,%0" : "=r"(boot_cr3));
  spinlock_init(&vm_lock);
  for (int i = 0; i < PT_LOCK_BUCKETS; i++)
    spinlock_init(&pt_locks[i]);
}
static uint64_t alloc_table(void) {
  uint64_t f = pmm_alloc_table();
  if (f)
    memset(phys_to_virt(f), 0, 4096);
  return f;
}

static int map_nolock(uint64_t *p4, uint64_t va, uint64_t pa, uint64_t fl,
                      int only_if_absent, uint64_t *old_out) {
  int i4 = (va >> 39) & 511, i3 = (va >> 30) & 511, i2 = (va >> 21) & 511,
      i1 = (va >> 12) & 511;
  if (!(p4[i4] & PTE_P)) {
    uint64_t f = alloc_table();
    if (!f)
      return -1;
    p4[i4] = f | 0x07;
  }
  uint64_t *p3 = (uint64_t *)phys_to_virt(p4[i4] & MASK);
  if (!(p3[i3] & PTE_P)) {
    uint64_t f = alloc_table();
    if (!f)
      return -1;
    p3[i3] = f | 0x07;
  }
  uint64_t *p2 = (uint64_t *)phys_to_virt(p3[i3] & MASK);
  if ((p2[i2] & PTE_P) && (p2[i2] & 0x80)) {
    uint64_t old = p2[i2];
    uint64_t base2 = old & ~0x1FFFFFULL;
    uint64_t fl2 = (old & 0xFFF) & ~0x80ULL;
    uint64_t pt = alloc_table();
    if (!pt)
      return -1;
    uint64_t *p1t = (uint64_t *)phys_to_virt(pt);
    for (int j = 0; j < 512; j++)
      p1t[j] = (base2 + (uint64_t)j * 4096) | fl2 | 0x01;
    p2[i2] = pt | 0x07;
  }
  if (!(p2[i2] & PTE_P)) {
    uint64_t f = alloc_table();
    if (!f)
      return -1;
    p2[i2] = f | 0x07;
  }
  uint64_t *p1 = (uint64_t *)phys_to_virt(p2[i2] & MASK);
  if (only_if_absent && (p1[i1] & PTE_P))
    return 0;
  uint64_t old = p1[i1];
  p1[i1] = pa | fl;
  if ((old & PTE_P) && (old & 0x4) && (old & MASK) != (pa & MASK)) {
    if (old_out)
      *old_out = old & MASK;
    else
      pmm_free(old & MASK);
  }
  return 1;
}
int vm_map_chk(uint64_t *p4, uint64_t va, uint64_t pa, uint64_t fl) {
  uint64_t old = 0;
  uint64_t flags = pt_lock_irqsave((uint64_t)p4);
  int r = map_nolock(phys_to_virt((uint64_t)p4), va, pa, fl, 0, &old);
  pt_unlock_irqrestore((uint64_t)p4, flags);
  if (r > 0) {
    tlb_shootdown((uint64_t)p4, va);
    if (old)
      pmm_free(old);
  }
  return r < 0 ? -1 : 0;
}
void vm_map(uint64_t *p4, uint64_t va, uint64_t pa, uint64_t fl) {
  vm_map_chk(p4, va, pa, fl);
}
int vm_map_if_absent(uint64_t *p4, uint64_t va, uint64_t pa, uint64_t fl) {
  uint64_t flags = pt_lock_irqsave((uint64_t)p4);
  int r = map_nolock(phys_to_virt((uint64_t)p4), va, pa, fl, 1, 0);
  pt_unlock_irqrestore((uint64_t)p4, flags);
  if (r > 0)
    tlb_shootdown((uint64_t)p4, va);
  return r;
}
void vm_map_kernel_shared(uint64_t va, uint64_t pa, uint64_t fl) {
  uint64_t flags;
  spin_lock_irqsave(&vm_lock, &flags);
  uint64_t *p4 = (uint64_t *)phys_to_virt(boot_cr3);
  if (!(p4[KSHARED_IDX] & PTE_P))
    p4[KSHARED_IDX] = alloc_table() | 0x03;
  map_nolock(p4, va, pa, fl, 0, 0);
  spin_unlock_irqrestore(&vm_lock, flags);
}

static void free_as_nolock(uint64_t p4_phys) {
  uint64_t *p4 = (uint64_t *)phys_to_virt(p4_phys);
  for (int i4 = 0; i4 < 256; i4++) {
    if (!(p4[i4] & PTE_P))
      continue;
    uint64_t p3_phys = p4[i4] & MASK;
    uint64_t *p3 = (uint64_t *)phys_to_virt(p3_phys);
    for (int i3 = 0; i3 < 512; i3++) {
      if (!(p3[i3] & PTE_P) || (p3[i3] & 0x80))
        continue;
      uint64_t p2_phys = p3[i3] & MASK;
      uint64_t *p2 = (uint64_t *)phys_to_virt(p2_phys);
      for (int i2 = 0; i2 < 512; i2++) {
        if (!(p2[i2] & PTE_P) || (p2[i2] & 0x80))
          continue;
        uint64_t p1_phys = p2[i2] & MASK;
        uint64_t *p1 = (uint64_t *)phys_to_virt(p1_phys);
        for (int i1 = 0; i1 < 512; i1++) {
          if ((p1[i1] & PTE_P) && (p1[i1] & 0x4))
            pmm_free(p1[i1] & MASK);
        }
        pmm_free_table(p1_phys);
      }
      pmm_free_table(p2_phys);
    }
    pmm_free_table(p3_phys);
  }
  pmm_free_table(p4_phys);
}

void vm_free_as(uint64_t *p4) {
  if (!p4 || (uint64_t)p4 == boot_cr3)
    return;
  tlb_shootdown((uint64_t)p4, TLB_SHOOT_ALL);
  uint64_t flags = pt_lock_irqsave((uint64_t)p4);
  free_as_nolock((uint64_t)p4);
  pt_unlock_irqrestore((uint64_t)p4, flags);
}

uint64_t *vm_new_as(void) {
  extern char _kernel_end[];
  uint64_t p4_phys = alloc_table();
  uint64_t p3_phys = alloc_table();
  uint64_t p2_phys = alloc_table();
  if (!p4_phys || !p3_phys || !p2_phys) {
    if (p4_phys) pmm_free_table(p4_phys);
    if (p3_phys) pmm_free_table(p3_phys);
    if (p2_phys) pmm_free_table(p2_phys);
    return 0;
  }
  uint64_t *p4 = (uint64_t *)phys_to_virt(p4_phys);
  uint64_t *p3 = (uint64_t *)phys_to_virt(p3_phys);
  uint64_t *p2 = (uint64_t *)phys_to_virt(p2_phys);

  uint64_t kend = ((uint64_t)_kernel_end + 0x1FFFFFULL) & ~0x1FFFFFULL;
  for (uint64_t pa = 0x10000000ULL; pa < kend; pa += 0x200000ULL)
    p2[(pa >> 21) & 511] = pa | 0x83;
  p3[0] = p2_phys | 0x07;
  p4[0] = p3_phys | 0x07;
  uint64_t *boot = (uint64_t *)phys_to_virt(boot_cr3);
  for (int i = 256; i < 512; i++)
    p4[i] = boot[i];
  return (uint64_t *)p4_phys;
}

static uint64_t clone_nolock(uint64_t src_phys) {
  uint64_t p4_phys = alloc_table();
  if (!p4_phys)
    return 0;
  uint64_t *src = (uint64_t *)phys_to_virt(src_phys);
  uint64_t *p4 = (uint64_t *)phys_to_virt(p4_phys);

  for (int i4 = 0; i4 < 512; i4++) {
    if (!(src[i4] & 1))
      continue;
    if (i4 >= 256) {
      p4[i4] = src[i4];
      continue;
    }

    uint64_t s3_phys = src[i4] & MASK;
    uint64_t *s3 = (uint64_t *)phys_to_virt(s3_phys);
    uint64_t d3_phys = alloc_table();
    if (!d3_phys)
      goto fail;
    uint64_t *d3 = (uint64_t *)phys_to_virt(d3_phys);
    p4[i4] = d3_phys | 0x07;

    for (int i3 = 0; i3 < 512; i3++) {
      if (!(s3[i3] & 1))
        continue;
      if (s3[i3] & 0x80) {
        d3[i3] = s3[i3];
        continue;
      }

      uint64_t s2_phys = s3[i3] & MASK;
      uint64_t *s2 = (uint64_t *)phys_to_virt(s2_phys);
      uint64_t d2_phys = alloc_table();
      if (!d2_phys)
        goto fail;
      uint64_t *d2 = (uint64_t *)phys_to_virt(d2_phys);
      d3[i3] = d2_phys | 0x07;

      for (int i2 = 0; i2 < 512; i2++) {
        if (!(s2[i2] & 1))
          continue;
        if (s2[i2] & 0x80) {
          d2[i2] = s2[i2];
          continue;
        }

        uint64_t s1_phys = s2[i2] & MASK;
        uint64_t *s1 = (uint64_t *)phys_to_virt(s1_phys);
        uint64_t d1_phys = alloc_table();
        if (!d1_phys)
          goto fail;
        uint64_t *d1 = (uint64_t *)phys_to_virt(d1_phys);
        d2[i2] = d1_phys | 0x07;

        for (int i1 = 0; i1 < 512; i1++) {
          uint64_t e = s1[i1];
          if (!(e & 1))
            continue;
          if (!(e & 0x4)) {
            d1[i1] = e;
            continue;
          }
          if (e & (0x02ULL | PTE_COW)) {
            uint64_t cow = (e & ~0x02ULL) | PTE_COW;
            s1[i1] = cow;
            d1[i1] = cow;
          } else {
            d1[i1] = e;
          }
          pmm_ref(e & MASK);
        }
      }
    }
  }
  return p4_phys;

fail:
  free_as_nolock(p4_phys);
  return 0;
}

uint64_t *vm_clone_as(uint64_t *src) {
  uint64_t flags = pt_lock_irqsave((uint64_t)src);
  uint64_t p4 = clone_nolock((uint64_t)src);
  pt_unlock_irqrestore((uint64_t)src, flags);
  __asm__ volatile("mov %0, %%cr3" ::"r"(src) : "memory");
  if (p4)
    tlb_shootdown((uint64_t)src, TLB_SHOOT_ALL);
  return (uint64_t *)p4;
}

__attribute__((unused)) static inline int is_canonical(uint64_t addr) {
  return (addr >> 47) == 0 || (addr >> 47) == 0x1FFFF;
}

static int cow_nolock(uint64_t cr3, uint64_t va) {
  if (!cr3) {
    return 0;
  }
  if (va < 0x1000 || va >= 0x0000800000000000ULL) {
    return 0;
  }

  uint64_t *p4 = (uint64_t *)phys_to_virt(cr3);
  uint64_t p4_idx = (va >> 39) & 511;
  uint64_t p4e = p4[p4_idx];
  if (!(p4e & 1)) {
    return 0;
  }

  uint64_t *p3 = (uint64_t *)phys_to_virt(p4e & MASK);
  uint64_t p3_idx = (va >> 30) & 511;
  uint64_t p3e = p3[p3_idx];
  if (!(p3e & 1)) {
    return 0;
  }
  if (p3e & 0x80) {
    return 0;
  }

  uint64_t *p2 = (uint64_t *)phys_to_virt(p3e & MASK);
  uint64_t p2_idx = (va >> 21) & 511;
  uint64_t p2e = p2[p2_idx];
  if (!(p2e & 1)) {
    return 0;
  }
  if (p2e & 0x80) {
    return 0;
  }

  uint64_t *p1 = (uint64_t *)phys_to_virt(p2e & MASK);
  uint64_t p1_idx = (va >> 12) & 511;
  uint64_t p1e = p1[p1_idx];
  if (!(p1e & 1)) {
    return 0;
  }
  if (!(p1e & 0x4)) {
    return 0;
  }
  if (!(p1e & PTE_COW)) {
    if ((p1e & 0x2) && (p1e & 0x4)) {
      __asm__ volatile("invlpg (%0)" ::"r"(va) : "memory");
      return 1;
    }
    return 0;
  }

  uint64_t oldpg = p1e & MASK;
  int claim = pmm_cow_claim(oldpg);
  if (claim < 0) {
    return 0;
  }
  if (claim == 1) {
    p1[p1_idx] = (p1e & ~PTE_COW) | 0x02;
    __asm__ volatile("invlpg (%0)" ::"r"(va) : "memory");
    return 1;
  }
  uint64_t newpg = pmm_alloc();
  if (!newpg) {
    pmm_cow_release(oldpg);
    return -1;
  }

  memcpy(phys_to_virt(newpg), phys_to_virt(oldpg), 4096);
  p1[p1_idx] = newpg | ((p1e & 0xFFF) & ~PTE_COW) | 0x02;
  pmm_cow_release(oldpg);
  pmm_free(oldpg);
  __asm__ volatile("invlpg (%0)" ::"r"(va) : "memory");
  return 1;
}

int vm_cow_handle(uint64_t *cr3, uint64_t va) {
  uint64_t flags = pt_lock_irqsave((uint64_t)cr3);
  int r = cow_nolock((uint64_t)cr3, va);
  pt_unlock_irqrestore((uint64_t)cr3, flags);
  if (r > 0)
    tlb_shootdown((uint64_t)cr3, va & ~0xFFFULL);
  return r;
}

void vm_map_np(uint64_t *cr3, uint64_t virt, uint64_t flags) {
  vm_map(cr3, virt, 0, flags);
}

#define USER_LIMIT_VA 0x0000800000000000ULL

static int user_page_ok_nolock(uint64_t *p4, uint64_t va) {
  uint64_t p4e = p4[(va >> 39) & 511];
  if (!(p4e & PTE_P) || !(p4e & 0x4))
    return 0;
  if (p4e & 0x80)
    return 1;
  uint64_t *p3 = (uint64_t *)phys_to_virt(p4e & MASK);
  uint64_t p3e = p3[(va >> 30) & 511];
  if (!(p3e & PTE_P) || !(p3e & 0x4))
    return 0;
  if (p3e & 0x80)
    return 1;
  uint64_t *p2 = (uint64_t *)phys_to_virt(p3e & MASK);
  uint64_t p2e = p2[(va >> 21) & 511];
  if (!(p2e & PTE_P) || !(p2e & 0x4))
    return 0;
  if (p2e & 0x80)
    return 1;
  uint64_t *p1 = (uint64_t *)phys_to_virt(p2e & MASK);
  uint64_t p1e = p1[(va >> 12) & 511];
  if (!(p1e & PTE_P) || !(p1e & 0x4))
    return 0;
  return 1;
}

int vm_user_range_ok(uint64_t cr3, uint64_t addr, uint64_t size) {
  if (size == 0)
    return 1;
  if (!cr3 || addr >= USER_LIMIT_VA)
    return 0;
  if (size > USER_LIMIT_VA - addr)
    return 0;
  uint64_t last = addr + size - 1;
  uint64_t va = addr & ~0xFFFULL;
  uint64_t end = last & ~0xFFFULL;
  uint64_t flags = pt_lock_irqsave(cr3);
  uint64_t *p4 = (uint64_t *)phys_to_virt(cr3);
  for (;;) {
    if (!user_page_ok_nolock(p4, va)) {
      pt_unlock_irqrestore(cr3, flags);
      return 0;
    }
    if (va >= end)
      break;
    va += 4096;
  }
  pt_unlock_irqrestore(cr3, flags);
  return 1;
}

int vm_user_fixup_write(uint64_t cr3, uint64_t va) {
  if (!cr3 || va >= USER_LIMIT_VA)
    return 0;
  uint64_t flags;
  int ret = 0;
  flags = pt_lock_irqsave(cr3);
  uint64_t *p4 = (uint64_t *)phys_to_virt(cr3);
  uint64_t p4e = p4[(va >> 39) & 511];
  if ((p4e & PTE_P) && !(p4e & 0x80)) {
    uint64_t *p3 = (uint64_t *)phys_to_virt(p4e & MASK);
    uint64_t p3e = p3[(va >> 30) & 511];
    if ((p3e & PTE_P) && !(p3e & 0x80)) {
      uint64_t *p2 = (uint64_t *)phys_to_virt(p3e & MASK);
      uint64_t p2e = p2[(va >> 21) & 511];
      if ((p2e & PTE_P) && !(p2e & 0x80)) {
        uint64_t *p1 = (uint64_t *)phys_to_virt(p2e & MASK);
        uint64_t *slot = &p1[(va >> 12) & 511];
        if ((*slot & PTE_P) && (*slot & 0x4) && !(*slot & 0x2)) {
          *slot |= 0x2;
          __asm__ volatile("invlpg (%0)" ::"r"(va) : "memory");
          ret = 1;
        }
      }
    }
  }
  pt_unlock_irqrestore(cr3, flags);
  if (ret)
    tlb_shootdown(cr3, va & ~0xFFFULL);
  return ret;
}

int vm_unmap_page(uint64_t cr3, uint64_t va) {
  if (!cr3)
    return 0;
  va &= ~0xFFFULL;
  uint64_t flags = pt_lock_irqsave(cr3);
  uint64_t *p4 = (uint64_t *)phys_to_virt(cr3);
  uint64_t phys = 0;
  int i4 = (va >> 39) & 511;
  if (!(p4[i4] & PTE_P))
    goto out;
  uint64_t *p3 = (uint64_t *)phys_to_virt(p4[i4] & MASK);
  int i3 = (va >> 30) & 511;
  if (!(p3[i3] & PTE_P) || (p3[i3] & 0x80))
    goto out;
  uint64_t *p2 = (uint64_t *)phys_to_virt(p3[i3] & MASK);
  int i2 = (va >> 21) & 511;
  if (!(p2[i2] & PTE_P) || (p2[i2] & 0x80))
    goto out;
  uint64_t *p1 = (uint64_t *)phys_to_virt(p2[i2] & MASK);
  int i1 = (va >> 12) & 511;
  uint64_t pte = p1[i1];
  if ((pte & PTE_P) && (pte & 0x4)) {
    phys = pte & MASK;
    p1[i1] = 0;
  }
out:
  pt_unlock_irqrestore(cr3, flags);
  if (phys) {
    tlb_shootdown(cr3, va);
    pmm_free(phys);
    return 1;
  }
  return 0;
}

int vm_protect_page(uint64_t cr3, uint64_t va, int prot) {
  if (!cr3)
    return 0;
  va &= ~0xFFFULL;
  uint64_t flags = pt_lock_irqsave(cr3);
  uint64_t *p4 = (uint64_t *)phys_to_virt(cr3);
  int changed = 0;
  int i4 = (va >> 39) & 511;
  if (!(p4[i4] & PTE_P))
    goto out;
  uint64_t *p3 = (uint64_t *)phys_to_virt(p4[i4] & MASK);
  int i3 = (va >> 30) & 511;
  if (!(p3[i3] & PTE_P) || (p3[i3] & 0x80))
    goto out;
  uint64_t *p2 = (uint64_t *)phys_to_virt(p3[i3] & MASK);
  int i2 = (va >> 21) & 511;
  if (!(p2[i2] & PTE_P) || (p2[i2] & 0x80))
    goto out;
  uint64_t *p1 = (uint64_t *)phys_to_virt(p2[i2] & MASK);
  int i1 = (va >> 12) & 511;
  uint64_t pte = p1[i1];
  if (!(pte & PTE_P) || !(pte & 0x4))
    goto out;
  uint64_t pa = pte & MASK;
  uint64_t nf = 0x05;
  if (prot & 2) {
    if (pmm_refcount(pa) > 1)
      nf |= PTE_COW;
    else
      nf |= 0x02;
  }
  p1[i1] = pa | nf;
  changed = 1;
out:
  pt_unlock_irqrestore(cr3, flags);
  if (changed)
    tlb_shootdown(cr3, va);
  return changed;
}

#endif

void vm_sanitize_boot_cr3(void) {
  extern uint64_t boot_cr3;
  uint64_t *p4 = (uint64_t *)phys_to_virt(boot_cr3);
  for (int i = 1; i < 512; i++)
    if (i != PHYS_MAP_IDX && i != KSHARED_IDX)
      p4[i] = 0;
}
