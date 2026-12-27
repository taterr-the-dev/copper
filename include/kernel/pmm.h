#ifndef _KERNEL_PMM_H
#define _KERNEL_PMM_H

#include <kernel/types.h>

#define PHYS_MAP_BASE 0xFFFF800000000000ULL
#define PHYS_MAP_SIZE (1024ULL * 1024 * 1024)
#define PMM_MAX_ORDER 10

static inline void *phys_to_virt(uint64_t pa) {
  return (void *)(PHYS_MAP_BASE + pa);
}

static inline uint64_t virt_to_phys(uint64_t va) {
  if (va >= PHYS_MAP_BASE && va < PHYS_MAP_BASE + PHYS_MAP_SIZE)
    return va - PHYS_MAP_BASE;
  return va;
}

void pmm_init(void);
uint64_t pmm_alloc(void);
uint64_t pmm_alloc_order(unsigned int order);
uint64_t pmm_alloc_table(void);
void pmm_free_order(uint64_t addr, unsigned int order);
void pmm_free_table(uint64_t addr);
int pmm_check_invariants(void);
uint64_t pmm_alloc_contig_top(size_t pages, uint64_t min_addr, uint64_t max_addr);
void pmm_free(uint64_t addr);
void pmm_ref(uint64_t addr);
int pmm_refcount(uint64_t addr);
int pmm_cow_claim(uint64_t addr);
void pmm_cow_release(uint64_t addr);
void pmm_stats(uint64_t *total, uint64_t *free_pages);

void pmm_add_region(uint64_t base, uint64_t len);
void pmm_reserve_region(uint64_t base, uint64_t len);

void pmm_reserve(uint64_t lo, uint64_t hi);

#endif
